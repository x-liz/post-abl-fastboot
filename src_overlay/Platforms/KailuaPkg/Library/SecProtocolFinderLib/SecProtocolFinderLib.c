/** @file
  Kailua (SM8550) SEC Protocol Finder Library.

  Resolves gEfiSchedIntfGuid and gEfiSecDtbGuid protocol tables from XBLCore.te
  using true 40-byte TE virtual RVAs (StrippedSize - sizeof(EFI_TE_IMAGE_HEADER)).
**/

#include <PiPei.h>
#include <IndustryStandard/PeImage.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/ConfigurationMapHelperLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/PlatformHobs.h>
#include <Library/PlatformMemoryMapLib.h>
#include <Library/SecProtocolFinderLib.h>

STATIC UINTN mSchedIntfAddr = 0;
STATIC UINTN mSecDtbOpsAddr = 0;

STATIC
UINT64
TeOffsetToVa (
  IN CONST EFI_TE_IMAGE_HEADER *TeHdr,
  IN UINT32                     Off
  )
{
  return TeHdr->ImageBase + (UINT64)Off + (UINT64)TeHdr->StrippedSize -
         (UINT64)sizeof (EFI_TE_IMAGE_HEADER);
}

STATIC
BOOLEAN
DecodeAdrp (
  IN  UINT32 Insn,
  IN  UINT64 PcVa,
  OUT UINT32 *Rd,
  OUT UINT64 *PageVa
  )
{
  INT32 Imm21;

  if ((Insn & 0x9F000000U) != 0x90000000U) {
    return FALSE;
  }

  *Rd = Insn & 0x1FU;
  if (*Rd == 31U) {
    return FALSE;
  }

  Imm21 = (INT32)((((Insn >> 5) & 0x7FFFFU) << 2) | ((Insn >> 29) & 0x3U));
  if ((Imm21 & (1 << 20)) != 0) {
    Imm21 -= (1 << 21);
  }

  *PageVa = (PcVa & ~0xFFFULL) + (UINT64)((INT64)Imm21 << 12);
  return TRUE;
}

STATIC
BOOLEAN
DecodeAddImm64 (
  IN  UINT32 Insn,
  OUT UINT32 *Rd,
  OUT UINT32 *Rn,
  OUT UINT64 *Imm
  )
{
  UINT32 Shift;

  if ((Insn & 0xFF800000U) != 0x91000000U) {
    return FALSE;
  }

  *Rd = Insn & 0x1FU;
  *Rn = (Insn >> 5) & 0x1FU;
  if (*Rd == 31U || *Rn == 31U) {
    return FALSE;
  }

  Shift = (Insn >> 22) & 0x1U;
  *Imm  = (UINT64)(((Insn >> 10) & 0xFFFU) << (Shift != 0U ? 12U : 0U));
  return TRUE;
}

STATIC
BOOLEAN
IsFlowTerminator (
  IN UINT32 Insn
  )
{
  if (Insn == 0xD65F03C0U) {
    return TRUE; /* RET */
  }
  if ((Insn & 0xFC000000U) == 0x94000000U) {
    return TRUE; /* BL */
  }
  if ((Insn & 0xFC000000U) == 0x14000000U) {
    return TRUE; /* B */
  }
  return FALSE;
}

STATIC
EFI_STATUS
LocateXblCoreTe (
  OUT UINT8                 **TeBaseOut,
  OUT UINT32                *FileSizeOut,
  OUT EFI_TE_IMAGE_HEADER   **TeHdrOut
  )
{
  EFI_STATUS                       Status;
  ARM_MEMORY_REGION_DESCRIPTOR_EX  PreFd;
  UINT64                           ScanStart;
  UINT64                           ScanEnd;
  UINT64                           Addr;

  ZeroMem (&PreFd, sizeof (PreFd));
  Status = LocateMemoryMapAreaByName ("FD Reserved I", &PreFd);
  if (EFI_ERROR (Status)) {
    Status = LocateMemoryMapAreaByName ("UEFI FD", &PreFd);
    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_ERROR, "KailuaSecFinder: failed to find FD Reserved I / UEFI FD\n"));
      return EFI_NOT_FOUND;
    }
  }

  ScanStart = PreFd.Address + 0x1000ULL;
  if (PreFd.Length <= 0x1040ULL) {
    return EFI_NOT_FOUND;
  }
  ScanEnd = PreFd.Address + PreFd.Length - 0x40ULL;

  for (Addr = ScanStart; Addr < ScanEnd; Addr += 4ULL) {
    if (*(UINT32 *)(UINTN)Addr == 0xAA645A56U) {
      UINT32 SecSize = (*(UINT32 *)(UINTN)(Addr - 4ULL)) & 0x00FFFFFFU;
      if (SecSize > sizeof (EFI_TE_IMAGE_HEADER) + 0x100U &&
          Addr + (UINT64)SecSize <= PreFd.Address + PreFd.Length) {
        *TeBaseOut   = (UINT8 *)(UINTN)Addr;
        *FileSizeOut = SecSize;
        *TeHdrOut    = (EFI_TE_IMAGE_HEADER *)(UINTN)Addr;
        return EFI_SUCCESS;
      }
    }
  }

  DEBUG ((EFI_D_ERROR, "KailuaSecFinder: XBLCore.te not found\n"));
  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
FindSecProtocolByGuid (
  IN  UINT8                     *TeBase,
  IN  UINT32                    FileSize,
  IN  CONST EFI_TE_IMAGE_HEADER *TeHdr,
  IN  CONST GUID                *KeyGuid,
  OUT UINTN                     *OutPhysAddr
  )
{
  UINT32  GuidOff;
  UINT32  CodeStart;
  UINT32  Off;
  UINT64  TeVaStart;
  UINT64  TeVaEnd;
  UINT64  GuidVa;
  UINTN   FallbackPhys = 0;

  *OutPhysAddr = 0;

  for (GuidOff = 0; GuidOff + sizeof (GUID) <= FileSize; GuidOff += 4U) {
    if (CompareMem (TeBase + GuidOff, KeyGuid, sizeof (GUID)) == 0) {
      break;
    }
  }
  if (GuidOff + sizeof (GUID) > FileSize) {
    DEBUG ((EFI_D_ERROR, "KailuaSecFinder: GUID not found in TE\n"));
    return EFI_NOT_FOUND;
  }

  TeVaStart = TeOffsetToVa (TeHdr, 0U);
  TeVaEnd   = TeOffsetToVa (TeHdr, FileSize);
  GuidVa    = TeOffsetToVa (TeHdr, GuidOff);

  CodeStart = (UINT32)(((UINTN)sizeof (EFI_TE_IMAGE_HEADER) +
                        (UINTN)TeHdr->NumberOfSections * EFI_IMAGE_SIZEOF_SECTION_HEADER + 3U) & ~3U);

  for (Off = CodeStart; Off + 8U <= FileSize; Off += 4U) {
    UINT32 Insn1 = *(UINT32 *)(TeBase + Off);
    UINT32 Rd1 = 0;
    UINT64 Page1 = 0;
    UINT32 D1;
    UINT32 GuidAddOff = 0;

    if (!DecodeAdrp (Insn1, TeOffsetToVa (TeHdr, Off), &Rd1, &Page1)) {
      continue;
    }

    for (D1 = 4U; D1 <= 20U && (Off + D1 + 4U) <= FileSize; D1 += 4U) {
      UINT32 Insn2 = *(UINT32 *)(TeBase + Off + D1);
      UINT32 Rd2 = 0, Rn2 = 0;
      UINT64 Imm2 = 0;
      if (IsFlowTerminator (Insn2)) {
        break;
      }
      if (DecodeAddImm64 (Insn2, &Rd2, &Rn2, &Imm2) && Rn2 == Rd1 && Rd2 == Rd1) {
        if ((Page1 + Imm2) == GuidVa) {
          GuidAddOff = Off + D1;
        }
        break;
      }
    }

    if (GuidAddOff == 0U) {
      continue;
    }

    /* Enclosing basic block window around GUID ADRP/ADD */
    UINT32 WinStart = (Off > CodeStart + 28U) ? (Off - 28U) : CodeStart;
    UINT32 WinEnd   = (GuidAddOff + 24U <= FileSize - 4U) ? (GuidAddOff + 24U) : (FileSize - 4U);
    UINT32 Cur;

    for (Cur = Off; Cur > WinStart; ) {
      Cur -= 4U;
      if (IsFlowTerminator (*(UINT32 *)(TeBase + Cur))) {
        WinStart = Cur + 4U;
        break;
      }
    }
    for (Cur = GuidAddOff + 4U; Cur < WinEnd; Cur += 4U) {
      if (IsFlowTerminator (*(UINT32 *)(TeBase + Cur))) {
        WinEnd = Cur;
        break;
      }
    }

    for (Cur = WinStart; Cur + 8U <= WinEnd; Cur += 4U) {
      UINT32 PInsn1 = *(UINT32 *)(TeBase + Cur);
      UINT32 PRd1 = 0;
      UINT64 PPage1 = 0;
      UINT32 Dp;

      if (!DecodeAdrp (PInsn1, TeOffsetToVa (TeHdr, Cur), &PRd1, &PPage1) || PRd1 == Rd1) {
        continue;
      }

      for (Dp = 4U; Dp <= 20U && (Cur + Dp) <= WinEnd; Dp += 4U) {
        UINT32 PInsn2 = *(UINT32 *)(TeBase + Cur + Dp);
        UINT32 PRd2 = 0, PRn2 = 0;
        UINT64 PImm2 = 0;
        if (IsFlowTerminator (PInsn2)) {
          break;
        }
        if (DecodeAddImm64 (PInsn2, &PRd2, &PRn2, &PImm2) && PRn2 == PRd1 && PRd2 == PRd1) {
          UINT64 CandVa = PPage1 + PImm2;
          if (CandVa != GuidVa && CandVa > TeVaStart && CandVa + 8ULL <= TeVaEnd) {
            UINTN CandPhys = (UINTN)TeBase + (UINTN)(CandVa - TeVaStart);
            if ((CandPhys & 0x7U) == 0U) {
              UINT64 HeadVal = *(UINT64 *)CandPhys;
              if ((HeadVal & 0xFFFF0000ULL) == 0x00010000ULL) {
                *OutPhysAddr = CandPhys;
                return EFI_SUCCESS;
              }
            }
            if (FallbackPhys == 0U) {
              FallbackPhys = CandPhys;
            }
          }
          break;
        }
      }
    }
  }

  if (FallbackPhys != 0U) {
    *OutPhysAddr = FallbackPhys;
    return EFI_SUCCESS;
  }

  return EFI_NOT_FOUND;
}

VOID
InitProtocolFinder (
  IN EFI_PHYSICAL_ADDRESS *ScheAddr,
  IN EFI_PHYSICAL_ADDRESS *XBLDTOpsAddr
  )
{
  EFI_STATUS          Status;
  UINT8               *TeBase = NULL;
  UINT32              FileSize = 0;
  EFI_TE_IMAGE_HEADER *TeHdr = NULL;

  if (mSchedIntfAddr == 0U && mSecDtbOpsAddr == 0U) {
    Status = LocateXblCoreTe (&TeBase, &FileSize, &TeHdr);
    if (!EFI_ERROR (Status)) {
      if (ScheAddr != NULL) {
        Status = FindSecProtocolByGuid (TeBase, FileSize, TeHdr, &gEfiSchedIntfGuid, &mSchedIntfAddr);
        DEBUG ((EFI_D_INFO, "KailuaSecFinder: SchedIntf Status=%r Addr=0x%lx\n", Status, (UINT64)mSchedIntfAddr));
      }
      if (XBLDTOpsAddr != NULL) {
        Status = FindSecProtocolByGuid (TeBase, FileSize, TeHdr, &gEfiSecDtbGuid, &mSecDtbOpsAddr);
        DEBUG ((EFI_D_INFO, "KailuaSecFinder: SecDtb Status=%r Addr=0x%lx\n", Status, (UINT64)mSecDtbOpsAddr));
      }
    }
  }

  if (ScheAddr != NULL && mSchedIntfAddr != 0U) {
    *ScheAddr = (EFI_PHYSICAL_ADDRESS)mSchedIntfAddr;
  }
  if (XBLDTOpsAddr != NULL && mSecDtbOpsAddr != 0U) {
    *XBLDTOpsAddr = (EFI_PHYSICAL_ADDRESS)mSecDtbOpsAddr;
  }
}

VOID
StartUpScheduler (
  VOID *PeiContinueBoot,
  VOID *AuxCoresEntryPoint
  )
{
  DEBUG ((EFI_D_INFO, "KailuaSecFinder: Single-core UEFI mode active\n"));
}

VOID
BootSecondaryCpu (
  UINTN CpuIdx
  )
{
  while (1) {
    asm volatile ("wfi\n\t" : : : "memory");
  }
}
