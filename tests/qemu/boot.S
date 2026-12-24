// A guest for tests/qemu.sh, in one sector: it finds the card's BAR 0, and
// uses it for ever. What it does it says at the debug port, a letter each:
//
//   s    it has started (again)
//   g    it has written all 1048576 entries of the GGTT's table
//   r    it has read registers 16384 times
//   !    a register wasn't what it should be
  .code16
  .globl _start
_start:
  cli
  xor %ax, %ax
  mov %ax, %ds
  lgdt table
  mov %cr0, %eax
  or $1, %al
  mov %eax, %cr0
  ljmp $8, $flat
  .code32
flat:
  mov $16, %ax
  mov %ax, %ds
  mov %ax, %es
  mov %ax, %ss
  mov $0x7c00, %esp
  mov $'s', %al
  out %al, $0xe9
  // Bus 0, device 4 (addr=4): its command register has memory and bus master on, and BAR 0 is below 4 GiB, as tests/qemu.sh sees to it.
  mov $0x80002010, %eax
  mov $0xcf8, %dx
  out %eax, %dx
  mov $0xcfc, %dx
  in %dx, %eax
  and $0xfffffff0, %eax
  mov %eax, %ebx
  mov $0x80002004, %eax
  mov $0xcf8, %dx
  out %eax, %dx
  mov $0xcfc, %dx
  mov $6, %ax
  out %ax, %dx
  // 64 bits at a time, by MMX: KVM knows that one where the table is not mapped, and few of SSE's.
  mov %cr0, %eax
  and $~4, %eax
  mov %eax, %cr0
  mov %cr4, %eax
  or $0x600, %eax
  mov %eax, %cr4
again:
  pxor %mm0, %mm0
  mov $1048576, %ecx
  lea 0x800000(%ebx), %edi
1:
  movq %mm0, (%edi)
  add $8, %edi
  test $1023, %ecx
  jnz 2f
  movl $0, 0xd8c(%ebx)
2:
  loop 1b
  mov $'g', %al
  out %al, $0xe9
  mov $16384, %ecx
3:
  mov 0xd8c(%ebx), %eax
  cmp $0x05004000, %eax
  je 4f
  mov $'!', %al
  out %al, $0xe9
4:
  loop 3b
  mov $'r', %al
  out %al, $0xe9
  jmp again

  .balign 8
entries:
  .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff
table:
  .word table - entries - 1
  .long entries
  .org 510
  .word 0xaa55
