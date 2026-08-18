/* Linker script for SPI boot stub -- fits in 4KB BRAM */

MEMORY {
    BRAM (rwx) : ORIGIN = 0x00000000, LENGTH = 0x1000
}

SECTIONS {
    .text : {
        *(.text.start)
        *(.text .text.*)
    } > BRAM

    .rodata : {
        *(.rodata .rodata.*)
    } > BRAM

    .data : {
        *(.data .data.*)
    } > BRAM

    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } > BRAM

    /DISCARD/ : {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame .eh_frame_hdr)
    }
}
