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
