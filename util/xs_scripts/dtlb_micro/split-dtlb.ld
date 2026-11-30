OUTPUT_ARCH(riscv)
ENTRY(_start)

SECTIONS
{
    . = 0x80000000;
    .text : { *(.text) }
    ASSERT(SIZEOF(.text) <= 4096, "the Sv39 test maps one code page")
    . = ALIGN(4096);
    .data : { *(.data) }
    ASSERT(. <= 0x80200000, "the test image overlaps its backing pages")
    /DISCARD/ : { *(.note.GNU-stack) }
}
