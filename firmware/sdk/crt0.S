.section .text.start,"ax",@progbits
.globl _start
.type _start,@function
_start:
    .option push
    .option norvc
    call main
1:
    j 1b
    .option pop
.size _start, .-_start

/* Keep a .data output section so mold places .bss after SRAM .data. */
.section .data,"aw",@progbits
.balign 4
.globl __bitling_data_anchor
__bitling_data_anchor:
    .word 0
