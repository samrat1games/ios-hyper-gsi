##
#
#  Copyright (c) 2011 - 2022, ARM Limited. All rights reserved.
#  Copyright (c) 2014, Linaro Limited. All rights reserved.
#  Copyright (c) 2015 - 2020, Intel Corporation. All rights reserved.
#  Copyright (c) 2018, Bingxing Wang. All rights reserved.
#  Copyright (c) Microsoft Corporation.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#
##

################################################################################
#
# Defines Section - statements that will be processed to create a Makefile.
#
################################################################################
[Defines]
  PLATFORM_NAME                  = popsicle
  PLATFORM_GUID                  = FA60399D-BE0B-4B8F-8C18-2F4B94B1EEC9
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/popsiclePkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = popsiclePkg/popsicle.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0

  #
  # 0 = SM8850-AC
  # 1 = SM8850-5-AC
  # 2 = SM8850-1-AD
  #
  SOC_TYPE                       = 0

!include KaanapaliPkg/KaanapaliPkg.dsc.inc

[BuildOptions]
  # Bring-up probe in SEC (SiliciumPkg/Sec/Sec.c): white screen, 10 s, PSCI reset.
  # Verified on the phone 2026-10-28: SEC runs, the framebuffer shows, PSCI reset works. Off for normal builds.
  #*_*_AARCH64_CC_FLAGS = -DPOPSICLE_SEC_PROBE=1

[PcdsFixedAtBuild]
  #
  # DDR Memory
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  #
  # UEFI Stack
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xC6E0D000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Xiaomi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"17 Pro Max"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"popsicle"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"2509FPN0BC"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"popsicle"

  #
  # Simple Frame Buffer
  #
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1200
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferDelay|1000          # (ios-hyper 12-13) 10 ms per debug line was ~18 s of black at boot
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2608
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  #
  # Platform PEI
  #
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"

[LibraryClasses]
  #
  # Memory Libraries
  #
  MemoryMapLib|popsiclePkg/Library/MemoryMapLib/MemoryMapLib.inf

  #
  # QCOM Libraries
  #
  ConfigurationMapLib|popsiclePkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf

  #
  # (ios-hyper 2026-12-12) the DEBUG log is not painted on the screen (over the boot menu); everything else as before
  #
  SerialPortLib|popsiclePkg/Library/SilentFrameBufferSerialPortLib/SilentFrameBufferSerialPortLib.inf

[Components]
  #
  # ACPI Tables
  #
  #popsicle/AcpiTables.inf
