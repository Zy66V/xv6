        # qemu -kernel loads the kernel at 0x80000000
        # and causes each hart (i.e. CPU) to jump there.
        # kernel.ld causes the following code to
        # be placed at 0x80000000.
.section .text
.global _entry
_entry:
        # 为 C 代码准备每个 hart 独立的早期栈。
        # stack0 定义在 start.c 中，每个 hart 占 4096 字节：
        #   sp = stack0 + (mhartid + 1) * 4096
        # 之所以加 1，是为了让 hart0 使用第一个完整页栈空间。
        la sp, stack0
        li a0, 1024*4
        csrr a1, mhartid
        addi a1, a1, 1
        mul a0, a0, a1
        add sp, sp, a0
        # 跳到 start.c，在机器态完成更完整的启动配置。
        call start
spin:
        j spin
