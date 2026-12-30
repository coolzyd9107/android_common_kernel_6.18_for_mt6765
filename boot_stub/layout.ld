ENTRY(entry)
gki_entry = 0x40200000;
SECTIONS {
 . = 0x40080000;
 .head : { KEEP(*(.text.entry)) *(.text .text.*) }
 . = ALIGN(4096);
 text_end = .;
 .data : { *(.rodata .rodata.*) *(.data .data.*) }
 .bss (NOLOAD) : { *(.bss .bss.*) }
 ASSERT(. <= 0x40120000, "decoder overlaps stack")
 . = 0x43600000;
 .packed : { KEEP(*(.c4payload)) }
 ASSERT(. <= 0x44800000, "compressed payload outside declared footprint")
 /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
