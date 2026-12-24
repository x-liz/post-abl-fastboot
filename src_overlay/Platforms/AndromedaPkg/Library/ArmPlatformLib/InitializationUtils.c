/** @file

  Copyright (c) 2022-2024 DuoWoA authors

  SPDX-License-Identifier: MIT

**/
#include <Library/BaseLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>

#include <Library/MemoryMapHelperLib.h>
#include <Library/PlatformPrePiLib.h>

#include "InitializationUtils.h"

VOID PablEarlyTrace(IN UINTN Stage);

VOID PablEarlyTrace(IN UINTN Stage)
{
  UINT64 FrameBufferBase;
  UINTN Width;
  UINTN Height;
  UINTN Bpp;
  UINTN TracePixels;
  UINTN TileWidth;
  UINTN TileHeight;
  UINTN SlotStride;
  UINTN StartX;
  UINTN SlotCount;
  UINTN SlotsPerRow;
  UINTN RowSpacing;
  volatile UINT32 *FrameBuffer;
  volatile UINT32 *TraceLine;

  if (!FixedPcdGetBool(PcdPablEarlyVerboseScreenLog)) {
    return;
  }

  FrameBufferBase = FixedPcdGet64(PcdPablEarlyTraceFrameBufferBase);
  Width = FixedPcdGet32(PcdMipiFrameBufferWidth);
  Height = FixedPcdGet32(PcdMipiFrameBufferHeight);
  Bpp = FixedPcdGet32(PcdMipiFrameBufferPixelBpp);
  TileWidth = 18U;
  TileHeight = 18U;
  SlotStride = 24U;
  StartX = 10U;
  SlotCount = 128U;
  SlotsPerRow = 32U;
  RowSpacing = 24U;

  if (FrameBufferBase == 0 || Width < 800U || Height < 128U || Bpp != 32) {
    return;
  }

  /*
   * Keep the early-stage indicator in a narrow strip at the top of the
   * framebuffer. Each tile is one milestone; green means completed, yellow
   * means the current milestone, and gray means not reached yet.
   *
   *  1-18  ModuleEntryPoint assembly
   * 19-37  CEntryPoint and ArmPlatformInitialize
   * 38-48  PrePiMain up to MemoryPeim
   * 49-58  MemoryPeim and early MMU configuration
   * 59-69  PrePiMain and scheduler selection
   * 70-74  FV decompression and LoadDxeCore handoff
   * 75-81  MemoryPeim descriptor-loop progress (every 8 entries)
   */
  FrameBuffer = (volatile UINT32 *)(UINTN)FrameBufferBase;
  TracePixels = Width * 90U;
  TraceLine = FrameBuffer;

  /*
   * Stages 75-81 are red sub-checkpoints inside the MemoryPeim descriptor
   * loop. Draw only the selected tile so the main stage remains visible.
   */
  if (Stage >= 75U && Stage <= 81U) {
    UINTN Tile = Stage - 1U;
    UINTN RowIndex = Tile / SlotsPerRow;
    UINTN ColumnIndex = Tile % SlotsPerRow;
    UINTN X = StartX + ColumnIndex * SlotStride;
    UINTN Y = RowIndex * RowSpacing;

    for (UINTN Row = 0; Row < TileHeight; Row++) {
      volatile UINT32 *TileLine = TraceLine + (Y + Row) * Width + X;
      for (UINTN Column = 0; Column < TileWidth; Column++) {
        TileLine[Column] = 0xFFFF2020U;
      }
      WriteBackInvalidateDataCacheRange(
          (VOID *)(UINTN)TileLine,
          TileWidth * sizeof(UINT32));
    }
    return;
  }

  for (UINTN Pixel = 0; Pixel < TracePixels; Pixel++) {
    TraceLine[Pixel] = 0xFF151515U;
  }

  for (UINTN Tile = 0; Tile < SlotCount; Tile++) {
    UINTN RowIndex = Tile / SlotsPerRow;
    UINTN ColumnIndex = Tile % SlotsPerRow;
    UINTN X = StartX + ColumnIndex * SlotStride;
    UINTN Y = RowIndex * RowSpacing;
    UINT32 Color = 0xFF3A3A3AU;

    if (Tile + 1U < Stage) {
      Color = 0xFF187020U;
    } else if (Tile + 1U == Stage) {
      Color = 0xFF00D0FFU;
    }

    for (UINTN Row = 0; Row < TileHeight; Row++) {
      volatile UINT32 *TileLine = TraceLine + (Y + Row) * Width + X;
      for (UINTN Column = 0; Column < TileWidth; Column++) {
        TileLine[Column] = Color;
      }
    }
  }

  WriteBackInvalidateDataCacheRange(
      (VOID *)(UINTN)TraceLine,
      TracePixels * sizeof(UINT32));
}

VOID InitializeSharedUartBuffers(VOID)
{
  PablEarlyTrace(23);

#if USE_SCREEN_FOR_SERIAL_OUTPUT == 1
  ARM_MEMORY_REGION_DESCRIPTOR_EX DisplayMemoryRegion;
  LocateMemoryMapAreaByName("Display Reserved", &DisplayMemoryRegion);

  // Setup Position counter
  INTN *pFbConPosition =
      (INTN
           *)(DisplayMemoryRegion.Address + (FixedPcdGet32(PcdMipiFrameBufferWidth) * FixedPcdGet32(PcdMipiFrameBufferHeight) * FixedPcdGet32(PcdMipiFrameBufferPixelBpp) / 8));

  *(pFbConPosition + 0) = 0;
  *(pFbConPosition + 1) = 0;
  /* Shared FBCON_WINDOW struct right after FBCON_POSITION: Magic='FWIN', MinRow=0 */
  *(volatile UINT32 *)(pFbConPosition + 2) = 0x4E495746U;
  *((volatile UINT32 *)(pFbConPosition + 2) + 1) = 0U;
  *(pFbConPosition + 3) = 0;
  WriteBackInvalidateDataCacheRange((VOID *)pFbConPosition, 32);
  PablEarlyTrace(24);

  if (FixedPcdGetBool(PcdPablEarlyVerboseScreenLog) &&
      DisplayMemoryRegion.Address != 0 &&
      FixedPcdGet32(PcdMipiFrameBufferPixelBpp) == 32) {
    UINT32 Width = FixedPcdGet32(PcdMipiFrameBufferWidth);
    volatile UINT32 *Fb32 = (volatile UINT32 *)(UINTN)DisplayMemoryRegion.Address;
    UINTN BarPixels = (UINTN)Width * 16U;
    for (UINTN i = 0; i < BarPixels; i++) {
      Fb32[i] = 0xFF00E5FFU;
    }
    WriteBackInvalidateDataCacheRange((VOID *)(UINTN)DisplayMemoryRegion.Address, BarPixels * 4U);
    *(pFbConPosition + 1) = 5;
    *(pFbConPosition + 3) = 5;
    WriteBackInvalidateDataCacheRange((VOID *)pFbConPosition, 32);
  }
  PablEarlyTrace(25);
#endif

  {
    ARM_MEMORY_REGION_DESCRIPTOR_EX KernelLogRegion;
    if (!EFI_ERROR(LocateMemoryMapAreaByName("Kernel Log", &KernelLogRegion)) &&
        KernelLogRegion.Address != 0 &&
        KernelLogRegion.Length >= 0x120000U) {
      volatile UINT32 *LiveHdr = (volatile UINT32 *)(UINTN)(KernelLogRegion.Address + 0x100000U);
      volatile UINT32 *PrevHdr = (volatile UINT32 *)(UINTN)(KernelLogRegion.Address + 0x110000U);

      InvalidateDataCacheRange((VOID *)(UINTN)LiveHdr, 0x20000U);

      /* Rotate surviving warm-reset live ring log into PREV before resetting live/RESV */
      if (LiveHdr[0] == 0x474C554DU &&
          LiveHdr[3] == 0xFFF0U &&
          LiveHdr[1] < 0xFFF0U &&
          LiveHdr[2] > 0U) {
        CONST volatile UINT8 *Src = (CONST volatile UINT8 *)LiveHdr;
        volatile UINT8 *Dst       = (volatile UINT8 *)PrevHdr;
        for (UINTN i = 0; i < 0x10000U; i++) {
          Dst[i] = Src[i];
        }
        PrevHdr[0] = 0x474F4C50U; /* 'PLOG' */
        WriteBackInvalidateDataCacheRange((VOID *)(UINTN)PrevHdr, 0x10000U);
      }

      LiveHdr[0] = 0x474C554DU; /* 'MULG' */
      LiveHdr[1] = 0U;
      LiveHdr[2] = 0U;
      LiveHdr[3] = 0xFFF0U;
      *((volatile UINT8 *)LiveHdr + 16) = 0;
      WriteBackInvalidateDataCacheRange((VOID *)(UINTN)LiveHdr, 64U);
    }
  }
  PablEarlyTrace(26);

  {
    ARM_MEMORY_REGION_DESCRIPTOR_EX ResvRegion;
    if (!EFI_ERROR(LocateMemoryMapAreaByName("UEFI RESV", &ResvRegion)) &&
        ResvRegion.Length >= 0x10000) {
      volatile UINT32 *RingHdr = (volatile UINT32 *)(UINTN)ResvRegion.Address;
      volatile UINT8  *RingData = (volatile UINT8 *)(UINTN)(ResvRegion.Address + 16);
      RingHdr[0] = 0x474C554DU; /* 'MULG' */
      RingHdr[1] = 0U;          /* WriteIdx */
      RingHdr[2] = 0U;          /* TotalWritten */
      RingHdr[3] = 0xFFF0U;     /* Capacity */
      RingData[0] = 0;
      WriteBackInvalidateDataCacheRange((VOID *)(UINTN)ResvRegion.Address, 64);
    }
  }
  PablEarlyTrace(27);

#if USE_MEMORY_FOR_SERIAL_OUTPUT == 1
  ARM_MEMORY_REGION_DESCRIPTOR_EX PStoreMemoryRegion;
  LocateMemoryMapAreaByName("PStore", &PStoreMemoryRegion);

  // Clear PStore area
  UINT8 *base = (UINT8 *)PStoreMemoryRegion.Address;
  for (UINTN i = 0; i < PStoreMemoryRegion.Length; i++) {
    base[i] = 0;
  }
#endif
}

VOID UartInit(VOID)
{
  PablEarlyTrace(21);
  SerialPortInitialize();
  PablEarlyTrace(22);
  InitializeSharedUartBuffers();
  PablEarlyTrace(28);

  DEBUG((EFI_D_INFO, "\nProject Mu on Surface Duo (AArch64)\n"));
  DEBUG(
      (EFI_D_INFO, "Firmware version %s built %a %a\n\n",
       (CHAR16 *)PcdGetPtr(PcdFirmwareVersionString), __TIME__, __DATE__));
  PablEarlyTrace(29);
}

VOID EarlyInitialization(VOID)
{
  PablEarlyTrace(20);

  // Initialize UART Serial
  UartInit();

  // Do platform specific initialization here
  PlatformInitialize();
  PablEarlyTrace(30);
}
