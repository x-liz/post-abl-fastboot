//
//  Copyright (c) 2011 - 2020, Arm Limited. All rights reserved.<BR>
//
//  SPDX-License-Identifier: BSD-2-Clause-Patent
//
//

#include <AsmMacroLib.h>

.text
.align 3

.set CTRL_SPAN_BIT, (1 << 23)

.macro PABL_EARLY_TRACE_ASM Stage
  mov   x16, #\Stage
  bl    _PablEarlyTraceAsm
.endm

ASM_FUNC(_ModuleEntryPoint)
  // Preserve stock ABL FDT physical address passed in x0 (BootShim preserves x0)
  mov   x19, x0
  PABL_EARLY_TRACE_ASM 1

  // Do early platform specific actions
  bl    ASM_PFX(ArmPlatformPeiBootAction)
  PABL_EARLY_TRACE_ASM 2

  // Get ID of this CPU in multi-core system
  bl    ASM_PFX(ArmReadMpidr)
  // Keep a copy of the MpId register value
  mov   x10, x0
  PABL_EARLY_TRACE_ASM 3

_SetSVCMode:
  mov x0, #0
  mov x1, #0

  /* First ensure all interrupts are disabled */
  bl ASM_PFX(ArmDisableInterrupts)
  PABL_EARLY_TRACE_ASM 4

  /* Ensure that the MMU and caches are off */
  bl ASM_PFX(ArmDisableCachesAndMmu)
  PABL_EARLY_TRACE_ASM 5

  /* Invalide I-Cache */
  bl ASM_PFX(ArmInvalidateInstructionCache)
  PABL_EARLY_TRACE_ASM 6

  /* Invalidate TLB */
  bl ASM_PFX(ArmInvalidateTlb)
  PABL_EARLY_TRACE_ASM 7

  mrs x0, sctlr_el1
  orr x0, x0, #CTRL_SPAN_BIT
  msr sctlr_el1, x0
  PABL_EARLY_TRACE_ASM 8

_SetupExceptionVector:
  ldr x0, =FixedPcdGet64(PcdCpuVectorBaseAddress)
  bl ArmWriteVBar
  PABL_EARLY_TRACE_ASM 9

  ldr x1, _NeverReturn
  add x2, x0, #0x800
  mov x3, x0

_FillVectors:
  stp     x1, x1, [x3], #16 /* Fill every 16 byte */
  cmp     x3, x2
  b.lt    _FillVectors
  PABL_EARLY_TRACE_ASM 10

_DonNotTrap_VFP_SIMD:
  mrs x0, CPACR_EL1
  /* Bit 20 and 21 */
  orr x0, x0, #0x300000
  msr CPACR_EL1, x0
  isb sy
  PABL_EARLY_TRACE_ASM 11

////////////////////////////////////////////////
// Patch: call lk scheduler related function. //
_CheckCpuId:                                  //
  /* Check if we are on primary core */       //
  // Core 0 MpIDR:                            //
  //   0xXX000000                             //
  and x0, x10, #0xFFFFFF                      //
  cbnz x0, _SetupSecondaryCoreStack           //
////////////////////////////////////////////////
  PABL_EARLY_TRACE_ASM 12

_SetupPrimaryCoreStack:
  ldr x0, =FixedPcdGet32(PcdPrePiStackBase)     /* Stack base arg0 */
  ldr x1, =FixedPcdGet32(PcdPrePiStackSize)     /* Stack size arg1 */

  /* Zero Init stack */
  add x2, x0, x1         /* End of Stack */
  mov x3, x0             /* Stack Base */

  mov v4.d[0], xzr
  mov v4.d[1], xzr
  mov v5.16b, v4.16b
  mov v6.16b, v4.16b
  mov v7.16b, v4.16b

_ClearStack:
  /* Assumes StackBase is 128-bit aligned, StackSize is a multiple of 64B */
  st4   {v4.16b, v5.16b, v6.16b, v7.16b}, [x3], #64  /* Fill every 64 bytes */
  cmp   x3, x2                                   /* Compare Size */
  b.lt  _ClearStack

  add sp, x2, xzr                                /* Initalize SP */
  PABL_EARLY_TRACE_ASM 13

_EnableCache:
  bl ASM_PFX(ArmDisableDataCache)
  PABL_EARLY_TRACE_ASM 14
  bl ASM_PFX(ArmEnableInstructionCache)
  PABL_EARLY_TRACE_ASM 15
  bl ASM_PFX(ArmEnableDataCache)
  PABL_EARLY_TRACE_ASM 16

_PrepareArguments:
  PABL_EARLY_TRACE_ASM 17
  mov   x0, x10
  mov   x1, x19
  mov   x2, x12
  PABL_EARLY_TRACE_ASM 18

  // Move sec startup address into a data register
  // Ensure we're jumping to FV version of the code (not boot remapped alias)
  ldr   x4, =ASM_PFX(CEntryPoint)

  // Set the frame pointer to NULL so any backtraces terminate here
  mov   x29, xzr

  // Jump to PrePiCore C code
  //    x0 = MpId
  //    x1 = UefiMemoryBase
  //    x2 = StacksBase
  blr   x4

//////////////////////////////////////////////////////////////////////////
// Patch: call lk scheduler related function.
  b _NeverReturn

// X0 = MpId
_SetupSecondaryCoreStack:
  // Calculate cpu index from MpId
  // WARN: Only consider aff1 currently
  ubfm x0, x0, #8, #11
  // Load stack base and size
  ldr x1, =FixedPcdGet32(PcdPrePiStackBase)
  ldr x2, =FixedPcdGet32(PcdPrePiStackSize)
  ldr x3, =FixedPcdGet32(PcdCoreCount)
  add x1, x1, x2                  // x1 = stack_top address

  cbnz x3, _SecondaryCalStackSize // Check for zero core count
  mov x3, #8 // Fallback to default core count

_SecondaryCalStackSize:
  // Get stack size per cpu
  udiv x3, x2, x3   // x3 = stack size per cpu
  // Calculate stack pointer address of this cpu
  mul x2, x0, x3    // offset = cpu_index * stack_size_per_cpu
  sub x2, x1, x2    // x2 = secondary_stack_top = stack_top - offset
  sub x3, x2, x3    // x3 = secondary_stack_base = secondary_stack_top - stack_size_per_cpu

  sub     x1, x0, #1
  lsl     x1, x1, #4              // x1 = (x0-1)*16
  ldr     x0, =0xDFC00000
  add     x0, x0, x1
  str     x2, [x0]
  add     x0, x0, #8
  str     x3, [x0]

  add sp, x2, xzr                                /* Initalize SP */

  /* Zero Init stack */
  mov v4.d[0], xzr
  mov v4.d[1], xzr
  mov v5.2d, v4.2d
  mov v6.2d, v4.2d
  mov v7.2d, v4.2d

_SecondaryClearStack:
  /* Assumes StackBase is 128-bit aligned, StackSize is a multiple of 64B */
  st4   {v4.2d, v5.2d, v6.2d, v7.2d}, [x3], #64  /* Fill every 64 bytes */
  cmp   x3, x2                                   /* Compare Size */
  b.lt  _SecondaryClearStack

_SecondaryEnableCache:
  bl ASM_PFX(ArmDisableDataCache)
  bl ASM_PFX(ArmEnableInstructionCache)
  bl ASM_PFX(ArmEnableDataCache)

  // Goto Secondary CEntry
  ldr   x4, =ASM_PFX(SecondaryCoreCEntry)

  // Set the frame pointer to NULL so any backtraces terminate here
  mov   x29, xzr

  // Ensure cache coherence
  dsb   sy
  dmb   ld
  isb

  // Jump to PrePiCore C code
  //    x0 = CpuIndex
  ubfm  x0, x10, #8, #11
  blr   x4
//
//////////////////////////////////////////////////////////////////////////

.align 3
_PablEarlyTraceAsm:
  ldr   x4, =FixedPcdGet64(PcdPablEarlyTraceFrameBufferBase)
  cbz   x4, .LEarlyTraceRet

  ldr   x5, =FixedPcdGet32(PcdMipiFrameBufferWidth)
  ldr   x6, =FixedPcdGet32(PcdMipiFrameBufferHeight)
  cmp   x5, #800
  b.lo  .LEarlyTraceRet
  cmp   x6, #64
  b.lo  .LEarlyTraceRet

  lsl   x14, x5, #2

  /* 32 tiles per row, each 18x18 with a 24-pixel horizontal pitch. */
  sub   x7, x16, #1
  and   x13, x7, #31
  lsr   x15, x7, #5
  add   x8, x14, x14, lsl #1
  lsl   x8, x8, #3
  mul   x15, x15, x8
  add   x4, x4, x15
  add   x8, x13, x13, lsl #1
  lsl   x8, x8, #3
  add   x8, x8, #10
  add   x13, x4, x8, lsl #2
  ldr   w6, =0xFFFFD000

  mov   x7, #18
.LEarlyTraceRow:
  mov   x8, x13
  mov   x9, #18
.LEarlyTraceColumn:
  str   w6, [x8], #4
  subs  x9, x9, #1
  b.ne  .LEarlyTraceColumn
  add   x13, x13, x14
  subs  x7, x7, #1
  b.ne  .LEarlyTraceRow

  sub   x15, x16, #1
  and   x15, x15, #31
  add   x8, x15, x15, lsl #1
  lsl   x8, x8, #3
  add   x8, x8, #10
  add   x15, x4, x8, lsl #2
  mov   x7, #18
.LEarlyTraceFlushRow:
  dc    civac, x15
  add   x8, x15, #32
  dc    civac, x8
  add   x8, x15, #64
  dc    civac, x8
  add   x15, x15, x14
  subs  x7, x7, #1
  b.ne  .LEarlyTraceFlushRow
  dsb   sy
  isb

.LEarlyTraceRet:
  ret

.align 3
_NeverReturn:
  b _NeverReturn
