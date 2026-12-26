/* QK 用户态入口：从栈上读 argc / argv / envp 再进 main。
 * 内核（elf.c 的 user_argv_stack）在栈顶摆的是 System V 形状：
 *   [argc][argv[0]...][NULL][envp NULL]      ← rsp 指到 argc 这
 * 所以这里不能假设 main(void)：exec 过来的程序要能看得到参数。 */
    .section .text
    .global _start
_start:
    xorl    %ebp, %ebp          /* 最外层帧，回溯到这里就停 */
    movq    (%rsp), %rdi        /* argc */
    leaq    8(%rsp), %rsi       /* argv = rsp + 8 */
    leaq    8(%rsp,%rdi,8), %rdx /* envp = argv + 8*(argc+1) */
    call    main
    movl    %eax, %edi          /* main 的返回值当 exit code */
    movl    $2, %eax            /* 2 = exit */
    int     $0x80
1:  jmp     1b
