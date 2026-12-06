.text
.macro CAP3 name, cap, orig, reg
.global \name
.type \name, %function
\name:
  sub sp, sp, #0x20
  stp x16, x17, [sp, #0x00]
  adrp x16, :got:\cap
  ldr x16, [x16, :got_lo12:\cap]
  str \reg, [x16]
  ldp x16, x17, [sp, #0x00]
  add sp, sp, #0x20
  adrp x16, :got:\orig
  ldr x16, [x16, :got_lo12:\orig]
  ldr x16, [x16]
  br x16
.size \name, . - \name
.endm

CAP3 cap_regblock, gCapBlock, gOrigCapBlock, x0
CAP3 cap_regitem, gCapItem, gOrigCapItem, x0
CAP3 cap_graphics, gCapGraphics, gOrigCapGraphics, x2
CAP3 cap_blocklookup, gCapLookup, gOrigCapLookup, x0

/* ActorRotation writer hook: preserve all arg/callee-save regs, call orig,
 * then rot_write_handler overwrites ActorRotation with native look values. */
.global rot_write_hook
.type rot_write_hook, %function
rot_write_hook:
  sub sp, sp, #0x140
  stp x0, x1, [sp, #0x00]
  stp x2, x3, [sp, #0x10]
  stp x4, x5, [sp, #0x20]
  stp x6, x7, [sp, #0x30]
  stp x16, x17, [sp, #0x40]
  stp x30, x29, [sp, #0x50]
  stp s0, s1, [sp, #0x60]
  stp s2, s3, [sp, #0x70]
  stp s4, s5, [sp, #0x80]
  stp s6, s7, [sp, #0x90]
  stp d8, d9, [sp, #0xa0]
  stp d10, d11, [sp, #0xb0]
  stp d12, d13, [sp, #0xc0]
  stp d14, d15, [sp, #0xd0]
  adrp x16, :got:gOrigRotWrite
  ldr x16, [x16, :got_lo12:gOrigRotWrite]
  ldr x16, [x16]
  blr x16
  bl rot_write_handler
  ldp s0, s1, [sp, #0x60]
  ldp s2, s3, [sp, #0x70]
  ldp s4, s5, [sp, #0x80]
  ldp s6, s7, [sp, #0x90]
  ldp d8, d9, [sp, #0xa0]
  ldp d10, d11, [sp, #0xb0]
  ldp d12, d13, [sp, #0xc0]
  ldp d14, d15, [sp, #0xd0]
  ldp x0, x1, [sp, #0x00]
  ldp x2, x3, [sp, #0x10]
  ldp x4, x5, [sp, #0x20]
  ldp x6, x7, [sp, #0x30]
  ldp x16, x17, [sp, #0x40]
  ldp x30, x29, [sp, #0x50]
  add sp, sp, #0x140
  ret
.size rot_write_hook, . - rot_write_hook

/* Second ActorRotation writer hook (downstream system). */
.global rot_write_hook2
.type rot_write_hook2, %function
rot_write_hook2:
  sub sp, sp, #0x140
  stp x0, x1, [sp, #0x00]
  stp x2, x3, [sp, #0x10]
  stp x4, x5, [sp, #0x20]
  stp x6, x7, [sp, #0x30]
  stp x16, x17, [sp, #0x40]
  stp x30, x29, [sp, #0x50]
  stp s0, s1, [sp, #0x60]
  stp s2, s3, [sp, #0x70]
  stp s4, s5, [sp, #0x80]
  stp s6, s7, [sp, #0x90]
  stp d8, d9, [sp, #0xa0]
  stp d10, d11, [sp, #0xb0]
  stp d12, d13, [sp, #0xc0]
  stp d14, d15, [sp, #0xd0]
  adrp x16, :got:gOrigRotWrite2
  ldr x16, [x16, :got_lo12:gOrigRotWrite2]
  ldr x16, [x16]
  blr x16
  bl rot_write_handler
  ldp s0, s1, [sp, #0x60]
  ldp s2, s3, [sp, #0x70]
  ldp s4, s5, [sp, #0x80]
  ldp s6, s7, [sp, #0x90]
  ldp d8, d9, [sp, #0xa0]
  ldp d10, d11, [sp, #0xb0]
  ldp d12, d13, [sp, #0xc0]
  ldp d14, d15, [sp, #0xd0]
  ldp x0, x1, [sp, #0x00]
  ldp x2, x3, [sp, #0x10]
  ldp x4, x5, [sp, #0x20]
  ldp x6, x7, [sp, #0x30]
  ldp x16, x17, [sp, #0x40]
  ldp x30, x29, [sp, #0x50]
  add sp, sp, #0x140
  ret
.size rot_write_hook2, . - rot_write_hook2
/* Second ActorRotation writer hook (downstream system). */
.global rot_write_hook3
.type rot_write_hook3, %function
rot_write_hook3:
  sub sp, sp, #0x140
  stp x0, x1, [sp, #0x00]
  stp x2, x3, [sp, #0x10]
  stp x4, x5, [sp, #0x20]
  stp x6, x7, [sp, #0x30]
  stp x16, x17, [sp, #0x40]
  stp x30, x29, [sp, #0x50]
  stp s0, s1, [sp, #0x60]
  stp s2, s3, [sp, #0x70]
  stp s4, s5, [sp, #0x80]
  stp s6, s7, [sp, #0x90]
  stp d8, d9, [sp, #0xa0]
  stp d10, d11, [sp, #0xb0]
  stp d12, d13, [sp, #0xc0]
  stp d14, d15, [sp, #0xd0]
  adrp x16, :got:gOrigRotWrite3
  ldr x16, [x16, :got_lo12:gOrigRotWrite3]
  ldr x16, [x16]
  blr x16
  bl rot_write_handler
  ldp s0, s1, [sp, #0x60]
  ldp s2, s3, [sp, #0x70]
  ldp s4, s5, [sp, #0x80]
  ldp s6, s7, [sp, #0x90]
  ldp d8, d9, [sp, #0xa0]
  ldp d10, d11, [sp, #0xb0]
  ldp d12, d13, [sp, #0xc0]
  ldp d14, d15, [sp, #0xd0]
  ldp x0, x1, [sp, #0x00]
  ldp x2, x3, [sp, #0x10]
  ldp x4, x5, [sp, #0x20]
  ldp x6, x7, [sp, #0x30]
  ldp x16, x17, [sp, #0x40]
  ldp x30, x29, [sp, #0x50]
  add sp, sp, #0x140
  ret
.size rot_write_hook3, . - rot_write_hook3
/* Second ActorRotation writer hook (downstream system). */
.global rot_write_hook4
.type rot_write_hook4, %function
rot_write_hook4:
  sub sp, sp, #0x140
  stp x0, x1, [sp, #0x00]
  stp x2, x3, [sp, #0x10]
  stp x4, x5, [sp, #0x20]
  stp x6, x7, [sp, #0x30]
  stp x16, x17, [sp, #0x40]
  stp x30, x29, [sp, #0x50]
  stp s0, s1, [sp, #0x60]
  stp s2, s3, [sp, #0x70]
  stp s4, s5, [sp, #0x80]
  stp s6, s7, [sp, #0x90]
  stp d8, d9, [sp, #0xa0]
  stp d10, d11, [sp, #0xb0]
  stp d12, d13, [sp, #0xc0]
  stp d14, d15, [sp, #0xd0]
  adrp x16, :got:gOrigRotWrite4
  ldr x16, [x16, :got_lo12:gOrigRotWrite4]
  ldr x16, [x16]
  blr x16
  bl rot_write_handler
  ldp s0, s1, [sp, #0x60]
  ldp s2, s3, [sp, #0x70]
  ldp s4, s5, [sp, #0x80]
  ldp s6, s7, [sp, #0x90]
  ldp d8, d9, [sp, #0xa0]
  ldp d10, d11, [sp, #0xb0]
  ldp d12, d13, [sp, #0xc0]
  ldp d14, d15, [sp, #0xd0]
  ldp x0, x1, [sp, #0x00]
  ldp x2, x3, [sp, #0x10]
  ldp x4, x5, [sp, #0x20]
  ldp x6, x7, [sp, #0x30]
  ldp x16, x17, [sp, #0x40]
  ldp x30, x29, [sp, #0x50]
  add sp, sp, #0x140
  ret
.size rot_write_hook4, . - rot_write_hook4

/* Fifth (final downstream) ActorRotation writer hook. */
.global rot_write_hook5
.type rot_write_hook5, %function
rot_write_hook5:
  sub sp, sp, #0x140
  stp x0, x1, [sp, #0x00]
  stp x2, x3, [sp, #0x10]
  stp x4, x5, [sp, #0x20]
  stp x6, x7, [sp, #0x30]
  stp x16, x17, [sp, #0x40]
  stp x30, x29, [sp, #0x50]
  stp s0, s1, [sp, #0x60]
  stp s2, s3, [sp, #0x70]
  stp s4, s5, [sp, #0x80]
  stp s6, s7, [sp, #0x90]
  stp d8, d9, [sp, #0xa0]
  stp d10, d11, [sp, #0xb0]
  stp d12, d13, [sp, #0xc0]
  stp d14, d15, [sp, #0xd0]
  adrp x16, :got:gOrigRotWrite5
  ldr x16, [x16, :got_lo12:gOrigRotWrite5]
  ldr x16, [x16]
  blr x16
  bl rot_write_handler
  ldp s0, s1, [sp, #0x60]
  ldp s2, s3, [sp, #0x70]
  ldp s4, s5, [sp, #0x80]
  ldp s6, s7, [sp, #0x90]
  ldp d8, d9, [sp, #0xa0]
  ldp d10, d11, [sp, #0xb0]
  ldp d12, d13, [sp, #0xc0]
  ldp d14, d15, [sp, #0xd0]
  ldp x0, x1, [sp, #0x00]
  ldp x2, x3, [sp, #0x10]
  ldp x4, x5, [sp, #0x20]
  ldp x6, x7, [sp, #0x30]
  ldp x16, x17, [sp, #0x40]
  ldp x30, x29, [sp, #0x50]
  add sp, sp, #0x140
  ret
.size rot_write_hook5, . - rot_write_hook5
