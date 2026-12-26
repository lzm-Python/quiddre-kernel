/* QK 用户态入口：从栈上读 argc / argv / envp 再进 main。
 * 内核（elf.c 的 user_argv_stack）在栈顶摆的是 System V 形状：
 *   [argc][argv[0]..][NULL][envp[0]..][NULL]      ← rsp 指到 argc 这一格
 * envp 先交给 libc 记着（getenv 要用），再当第三个参数原样递给 main。 */
    .section .text
    .global _start
_start:
    xorl    %ebp, %ebp            /* 最外层帧，回溯到这里就停 */
    movq    (%rsp), %r12          /* argc（r12/r13 是 callee-saved，跨调用不丢） */
    leaq    16(%rsp,%r12,8), %r13 /* envp = argv + 8*(argc+1) = rsp+16+8*argc */
    movq    %r13, %rdi
    call    __libc_envp
    movq    %r12, %rdi            /* argc */
    leaq    8(%rsp), %rsi         /* argv = rsp + 8 */
    movq    %r13, %rdx            /* envp */
    call    main
    movl    %eax, %edi            /* main 的返回值当 exit code */
    movl    $2, %eax              /* 2 = exit */
    int     $0x80
1:  jmp     1b
