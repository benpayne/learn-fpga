.section .text.start
.global _start

_start:
    li sp, 0x000FF0       /* Top of 4KB BRAM */
    call boot_main        /* Call C entry point */

    /* If boot_main returns, halt */
halt:
    j halt
