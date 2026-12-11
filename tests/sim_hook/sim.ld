SECTIONS
{
  . = 0x10000000;
  .text : { *(.text) }
  . = ALIGN(0x10000);
  .data : { *(.data) *(.bss) }
  /DISCARD/ : { *(.note*) *(.comment) }
}
