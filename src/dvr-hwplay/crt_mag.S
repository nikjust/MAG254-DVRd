    .text
    .globl _start
    .type _start, @function
_start:
    mov #0, r14
    mov.l @r15+, r5          /* argc */
    mov r15, r6              /* argv */
    mov.l r15, @-r15         /* arg7: stack_end */
    mov.l r4, @-r15          /* arg6: rtld_fini */
    mov #0, r0
    mov.l r0, @-r15          /* arg5: fini */
    mov.l .Lmain, r4         /* arg1: main */
    mov #0, r7               /* arg4: init */
    mov.l .Lstart, r1
    jsr @r1
    nop
    mov.l .Labort, r1
    jsr @r1
    nop
    .align 2
.Lmain:
    .long main
.Lstart:
    .long __libc_start_main
.Labort:
    .long abort
