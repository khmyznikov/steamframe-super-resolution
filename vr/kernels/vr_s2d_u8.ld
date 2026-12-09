ENTRY(tl_entry)
SECTIONS {
 . = 0x88ff0000;
 .payload : { *(.text.rg_entry) *(.text*) *(.rodata*) }
 .data : { *(.data*) *(.sdata*) }
 .bss : { *(.bss*) *(.sbss*) *(COMMON) }
 ASSERT(SIZEOF(.payload) <= 0x4f80, "vr_s2d_u8 image overlaps its 20 KiB seal vector")
 ASSERT(SIZEOF(.data) == 0, "vr_s2d_u8 image must be read-only")
 ASSERT(SIZEOF(.bss) == 0, "vr_s2d_u8 image must not depend on BSS")
 /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
