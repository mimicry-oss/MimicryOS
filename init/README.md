# MimicryOS init / 服务管理器 — M0 状态机

按各自设计规范附录 A 的 **M0** 实现：状态机与内核解耦，用模拟内核在主机上测试。

## 范围

| 目录 | 规范 | 覆盖的验收 |
|---|---|---|
| `init/` | init 设计规范 v0.1 第 11 节 | 顺序启动、READY 超时、级联重启、失败上限、SPAWN 请求校验、TERMINATE 来源、关机/重启、不退出 |
| `svcmgr/` | 服务管理器设计规范 v0.1 第 16 节 | 服务表校验、run_at_load、按需启动+CHECK_IN、LOOKUP 权限、keep_alive、世代切换 |

## 测试

```sh
(cd init && sh build.sh)
(cd svcmgr && sh build.sh)
```

CI 的 `init-svcmgr-host-tests` job 每次 push/PR 自动运行。

## 与规范 M1+ 的衔接

- 平台接口 `init_platform` / `svc_platform` 就是规范里"状态机对外依赖的几个函数"，
  M1 时把主机模拟实现换成真实系统调用（SPAWN、任务退出通知、终止任务、IPC）。
- 当前 `init_create` 一被调用就启动引导表第一项（fs），fs READY 后再启动 svcmgr，
  符合规范 4 节固定顺序。
- 未实现（属 M1+）：从镜像内嵌程序装载引导组件（I6）、任务退出通知（I2）、
  关机/重启内核调用（I7）、能力随 IPC 传递（I4/I5）。
