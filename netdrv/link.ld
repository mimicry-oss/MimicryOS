/* netdrv/link.ld — 用户态服务平坦二进制链接脚本
 *
 * 网络规范 §8: 平坦二进制装载到 0x400000, 代码位置无关, 不依赖 .bss。
 * 所有可加载段紧邻排列 (不按 0x1000 分页对齐), 这样 objcopy -O binary
 * 提取出的平坦镜像里, 段之间的相对偏移与链接地址一致, RIP 相对寻址
 * 在重定位后依然成立。
 *
 * .bss 不出现在任何 PT_LOAD 里 —— 规范要求不得依赖 .bss。
 */

ENTRY(_start)

SECTIONS
{
    . = 0x400000;

    .text : {
        *(.text*)
    }

    .rodata : {
        *(.rodata*)
    }

    /* 令牌段: 固定 VMA 偏移 0x1000 (内核 NETDRV_TOKEN_OFF 硬编码对应)。
     * [fix] 此前段为空被链接器丢弃, 内核却按 0x5B0 写令牌 — 恰好补丁了
     * tx_poll 的活代码 (rep movsb 处页错误的真因)。固定偏移 + 段内
     * 放真实内容, 双向对齐。 */
    . = 0x401000;
    .netdrv_tokens : {
        __netdrv_tokens_start = .;
        *(.netdrv_tokens*)
        __netdrv_tokens_end = .;
    }

    .data : {
        *(.data*)
    }

    /* .bss 故意不输出: 服务不得依赖未初始化数据 */
    /DISCARD/ : {
        *(.bss*)
        *(.comment)
        *(.note*)
    }
}
