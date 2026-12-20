//! init 状态机（init 规范第 4/5/6/7/11 节）
//!
//! 与内核解耦：对外只依赖"收发 IPC、启动进程、终止任务、读时间、
//! 写控制台、关机重启"这几个函数（规范 §10），主机侧可用模拟内核测试。

pub const MAX_BOOT: usize = 4;
pub const READY_TIMEOUT: u32 = 3000;   /* 30 秒 = 3000 tick（100Hz） */
pub const FAIL_WINDOW: u32 = 1000;     /* 10 秒 */
pub const MAX_FAILS: u32 = 3;
pub const REQ_MAX: usize = 4096;
pub const PATH_MAX: usize = 1024;
pub const ARGC_MAX: usize = 16;
pub const ARG_MAX: usize = 255;
pub const CAPC_MAX: usize = 8;
pub const SHUTDOWN_STEP: u32 = 3000;    /* 每步 30 秒 */
pub const MANAGED_MAX: usize = 64;

pub const OK: i32 = 0;
pub const EINVAL: i32 = -1;
pub const EBADREQ: i32 = -2;
pub const EFORBIDDEN: i32 = -3;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum State {
    Boot,
    ReadyWait,
    Running,
    Halted,
    Shutdown,
    Reboot,
}

#[derive(Clone, Copy)]
pub struct BootEntry {
    pub name: &'static str,
    pub program_id: u32,
    pub ready_timeout: u32,
}

pub trait Platform {
    /// 启动进程：返回任务标识，负数失败
    fn spawn(&mut self, program_id: u32, role: u32) -> i32;
    /// 终止任务
    fn terminate(&mut self, task: i32) -> i32;
    /// 当前 tick
    fn now(&mut self) -> u32;
    /// 写控制台
    fn console(&mut self, msg: &str);
    fn shutdown(&mut self);
    fn reboot(&mut self);
}

pub const ROLE_FS: u32 = 1;
pub const ROLE_SVCMGR: u32 = 2;
pub const ROLE_SERVICE: u32 = 3;

pub struct Init<P: Platform> {
    table: &'static [BootEntry],
    plat: P,
    pub state: State,
    boot_index: usize,
    boot_task: [i32; MAX_BOOT],
    boot_started: [u32; MAX_BOOT],
    fail_count: [u32; MAX_BOOT],
    last_fail_tick: [u32; MAX_BOOT],
    managed: [i32; MANAGED_MAX],
    managed_count: usize,
    shutdown_step: u32,
    shutdown_step_tick: u32,
}

impl<P: Platform> Init<P> {
    pub fn new(table: &'static [BootEntry], plat: P) -> Result<Self, i32> {
        if table.is_empty() || table.len() > MAX_BOOT {
            return Err(EINVAL);
        }
        let mut me = Init {
            table,
            plat,
            state: State::Boot,
            boot_index: 0,
            boot_task: [-1; MAX_BOOT],
            boot_started: [0; MAX_BOOT],
            fail_count: [0; MAX_BOOT],
            last_fail_tick: [0; MAX_BOOT],
            managed: [-1; MANAGED_MAX],
            managed_count: 0,
            shutdown_step: 0,
            shutdown_step_tick: 0,
        };
        /* 规范 5.1: init 一被内核拉起就立即启动引导表第一项 */
        me.boot_start(0);
        Ok(me)
    }

    fn boot_start(&mut self, idx: usize) {
        let e = self.table[idx];
        let role = if idx == 0 {
            ROLE_FS
        } else if idx == 1 && self.table.len() > 1 {
            ROLE_SVCMGR
        } else {
            ROLE_SERVICE
        };
        let task = self.plat.spawn(e.program_id, role);
        if task < 0 {
            let now = self.plat.now();
            self.fail_count[idx] += 1;
            self.last_fail_tick[idx] = now;
            self.plat.console("init: boot start failed");
            if self.fail_count[idx] >= MAX_FAILS {
                self.state = State::Halted;
                self.plat.console("init: max fails, halting (no exit)");
            }
            return;
        }
        self.boot_task[idx] = task;
        self.boot_started[idx] = self.plat.now();
        self.boot_index = idx;
        self.state = State::ReadyWait;
    }

    /// 规范 5.2: 记录失败并级联重启
    fn record_fail_and_restart(&mut self, idx: usize) {
        let now = self.plat.now();
        if now.wrapping_sub(self.last_fail_tick[idx]) >= FAIL_WINDOW {
            self.fail_count[idx] = 0;
        }
        self.fail_count[idx] += 1;
        self.last_fail_tick[idx] = now;

        if self.fail_count[idx] >= MAX_FAILS {
            self.state = State::Halted;
            self.plat.console("init: repeated failure, waiting (no exit)");
            return;
        }

        /* 终止该项之后的所有项 */
        for i in (idx + 1)..self.table.len() {
            if self.boot_task[i] >= 0 {
                self.plat.terminate(self.boot_task[i]);
                self.boot_task[i] = -1;
            }
        }
        /* 终止服务管理器请求启动的所有进程 */
        for i in 0..self.managed_count {
            if self.managed[i] >= 0 {
                self.plat.terminate(self.managed[i]);
            }
        }
        self.managed_count = 0;

        /* 重启该项 */
        let t = self.boot_task[idx];
        if t >= 0 {
            self.plat.terminate(t);
        }
        self.boot_task[idx] = -1;
        self.state = State::Boot;
        self.boot_start(idx);
    }

    fn check_ready_timeout(&mut self) {
        if self.state != State::ReadyWait {
            return;
        }
        let idx = self.boot_index;
        let now = self.plat.now();
        if now.wrapping_sub(self.boot_started[idx]) >= self.table[idx].ready_timeout {
            self.plat.console("init: READY timeout");
            self.record_fail_and_restart(idx);
        }
    }

    /// 规范 6.6: 校验 SPAWN 请求区, 任何一项不合法都拒绝
    pub fn validate_spawn_request(req: &[u8]) -> i32 {
        if req.len() < 12 || req.len() > REQ_MAX {
            return EBADREQ;
        }
        let rd32 = |o: usize| -> u32 {
            req[o] as u32 | ((req[o + 1] as u32) << 8) | ((req[o + 2] as u32) << 16)
                | ((req[o + 3] as u32) << 24)
        };
        let mut off = 0usize;
        let path_len = rd32(off) as usize;
        off += 4;
        let argc = rd32(off) as usize;
        off += 4;
        let capc = rd32(off) as usize;
        off += 4;
        if path_len == 0 || path_len > PATH_MAX {
            return EBADREQ;
        }
        if argc > ARGC_MAX || capc > CAPC_MAX {
            return EBADREQ;
        }
        if off + path_len > req.len() {
            return EBADREQ;
        }
        off += path_len;
        for _ in 0..argc {
            if off + 4 > req.len() {
                return EBADREQ;
            }
            let alen = rd32(off) as usize;
            off += 4;
            if alen > ARG_MAX || off + alen > req.len() {
                return EBADREQ;
            }
            off += alen;
        }
        if off + capc * 4 > req.len() {
            return EBADREQ;
        }
        OK
    }

    fn do_spawn(&mut self, req: &[u8]) -> i32 {
        if Self::validate_spawn_request(req) != OK {
            return EBADREQ;
        }
        let task = self.plat.spawn(0x1000, ROLE_SERVICE);
        if task < 0 {
            return EINVAL;
        }
        if self.managed_count < MANAGED_MAX {
            self.managed[self.managed_count] = task;
            self.managed_count += 1;
        }
        OK
    }

    /// 规范 6.4: 只能终止由服务管理器请求启动的任务
    fn do_terminate(&mut self, task: i32) -> i32 {
        for i in 0..self.managed_count {
            if self.managed[i] == task {
                self.plat.terminate(task);
                for j in i..(self.managed_count - 1) {
                    self.managed[j] = self.managed[j + 1];
                }
                self.managed_count -= 1;
                return OK;
            }
        }
        EFORBIDDEN
    }

    /// 规范 7: 关机流程, 每步超时后仍继续
    fn shutdown_step_advance(&mut self) {
        let now = self.plat.now();
        if now.wrapping_sub(self.shutdown_step_tick) < SHUTDOWN_STEP {
            return;
        }
        match self.shutdown_step {
            0 => self.plat.console("init: shutdown step 1 (svcmgr stop)"),
            1 => self.plat.console("init: shutdown step 2 (fs sync)"),
            2 => {
                for i in 0..self.managed_count {
                    if self.managed[i] >= 0 {
                        self.plat.terminate(self.managed[i]);
                    }
                }
                self.managed_count = 0;
            }
            3 => {
                if self.state == State::Shutdown {
                    self.plat.shutdown();
                } else {
                    self.plat.reboot();
                }
                return;
            }
            _ => {}
        }
        self.shutdown_step += 1;
        self.shutdown_step_tick = now;
    }

    /// 处理一个事件。init 任何情况下都不退出。
    pub fn handle(&mut self, evt: Event) -> i32 {
        /* 安全红线 1: HALTED 只响应时钟与关机/重启 */
        if self.state == State::Halted
            && !matches!(evt, Event::Tick | Event::Shutdown | Event::Reboot)
        {
            return OK;
        }
        match evt {
            Event::Tick => {
                if self.state == State::Shutdown || self.state == State::Reboot {
                    self.shutdown_step_advance();
                } else {
                    self.check_ready_timeout();
                }
                OK
            }
            Event::Ready(task) => {
                if self.state == State::ReadyWait {
                    let idx = self.boot_index;
                    if task != self.boot_task[idx] {
                        return OK; /* 非当前项的 READY 忽略 */
                    }
                    self.boot_index += 1;
                    if self.boot_index >= self.table.len() {
                        self.state = State::Running;
                        self.plat.console("init: all boot components READY");
                    } else {
                        self.boot_start(self.boot_index);
                    }
                }
                OK
            }
            Event::TaskExit(task) => {
                for i in 0..self.table.len() {
                    if self.boot_task[i] == task {
                        self.record_fail_and_restart(i);
                        return OK;
                    }
                }
                for i in 0..self.managed_count {
                    if self.managed[i] == task {
                        for j in i..(self.managed_count - 1) {
                            self.managed[j] = self.managed[j + 1];
                        }
                        self.managed_count -= 1;
                        return OK;
                    }
                }
                OK
            }
            Event::SpawnReq => OK, /* 由调用方经 do_spawn 处理 */
            Event::TerminateReq(task) => self.do_terminate(task),
            Event::Shutdown => {
                self.state = State::Shutdown;
                self.shutdown_step = 0;
                self.shutdown_step_tick = self.plat.now();
                OK
            }
            Event::Reboot => {
                self.state = State::Reboot;
                self.shutdown_step = 0;
                self.shutdown_step_tick = self.plat.now();
                OK
            }
        }
    }

    /// 服务管理器请求启动进程: 返回新任务标识, 负数失败
    pub fn spawn_service(&mut self, req: &[u8]) -> i32 {
        self.do_spawn(req)
    }
}

pub enum Event {
    Ready(i32),
    TaskExit(i32),
    Tick,
    SpawnReq,
    TerminateReq(i32),
    Shutdown,
    Reboot,
}
