[PcdsFixedAtBuild.common]
  gArmTokenSpaceGuid.PcdSystemMemorySize|0x200000000        # 8GB baseline (RamPartitionDxe probes full RAM)

  # NO_AVB KeyMint fallback matches fuxi V14.0.32.0.TMCCNXM (Android 13, 2023-08-01).
  gQcomTokenSpaceGuid.PcdPablNoAvbFallbackOsVersion|0x00034000
  gQcomTokenSpaceGuid.PcdPablNoAvbFallbackSecurityPatch|0x00000978

  # Xiaomi 13 (M3 / fuxi) 1080x2400 AMOLED CMD-mode
  gAndromedaPkgTokenSpaceGuid.PcdMipiFrameBufferWidth|1080
  gAndromedaPkgTokenSpaceGuid.PcdMipiFrameBufferHeight|2400

  # Display Caller
  gAndromedaPkgTokenSpaceGuid.PcdDisplayCallerExitDisableDisplay|TRUE
  gAndromedaPkgTokenSpaceGuid.PcdDisplayCallerStallBeforeEnable|1000

  # SMBIOS Info (Xiaomi 13 / fuxi / 2211133C)
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosSystemBrand|"Xiaomi"
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Xiaomi 13"
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"Xiaomi 13"
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"2211133C"
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosBoardModel|"fuxi"

  gAndromedaPkgTokenSpaceGuid.PcdABLProduct|"fuxi"

  # Temporary bring-up visibility for the early PrePi failure.
  gAndromedaPkgTokenSpaceGuid.PcdPablEarlyVerboseScreenLog|TRUE
  gAndromedaPkgTokenSpaceGuid.PcdPablEarlyTraceFrameBufferBase|0xB8000000

[PcdsDynamicDefault.common]
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoHorizontalResolution|1080
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoVerticalResolution|2400
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoHorizontalResolution|1080
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoVerticalResolution|2400
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutColumn|135  # = 1080 / EFI_GLYPH_WIDTH(8)
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutRow|126     # = 2400 / EFI_GLYPH_HEIGHT(19)
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutColumn|135       # = 1080 / EFI_GLYPH_WIDTH(8)
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutRow|126          # = 2400 / EFI_GLYPH_HEIGHT(19)
