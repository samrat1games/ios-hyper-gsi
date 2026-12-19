  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF MdeModulePkg/Universal/PCD/Dxe/Pcd.inf

  INF Binaries/popsicle/QcomPkg/Drivers/EnvDxe/EnvDxeEnhanced.inf

  INF MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf
  INF MdeModulePkg/Universal/StatusCodeHandler/RuntimeDxe/StatusCodeHandlerRuntimeDxe.inf
  INF ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  INF MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  INF MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf

  INF Binaries/popsicle/QcomPkg/Drivers/ShmBridgeDxe/ShmBridgeDxeLA.inf
  INF Binaries/popsicle/QcomPkg/Drivers/TzDxe/ScmDxeCompat.inf
  INF Binaries/popsicle/QcomPkg/Drivers/TzDxe/TzDxeLA.inf

  INF MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf
  INF MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf
  INF MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf
  INF EmbeddedPkg/EmbeddedMonotonicCounter/EmbeddedMonotonicCounter.inf
  INF MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf
  INF EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf
  INF EmbeddedPkg/MetronomeDxe/MetronomeDxe.inf
  INF MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf
  INF ArmPkg/Drivers/ArmGicDxe/ArmGicDxe.inf
  INF ArmPkg/Drivers/TimerDxe/TimerDxe.inf

  INF Binaries/popsicle/QcomPkg/Drivers/ChipInfoDxe/ChipInfoDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/PlatformInfoDxe/PlatformInfoDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/DALSYSDxe/DALSYSDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/HALIOMMUDxe/HALIOMMUDxe.inf 
  INF Binaries/popsicle/QcomPkg/Drivers/HWIODxe/HWIODxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/QupDxe/QupDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/GpiDxe/GpiDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/I2CDxe/I2CDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/I3CMasterDxe/I3CMasterDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/SPIDxe/SPIDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/TLMMDxe/TLMMDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/PmicDxe/PmicDxeLa.inf

  INF MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf

  INF Binaries/popsicle/MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  INF Binaries/popsicle/MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf

  INF FatPkg/EnhancedFatDxe/Fat.inf
  INF MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf

  # UFSDxe ON (ios-hyper 12-12: the slot b menu needs the storage; = the 11-23 03:44 build in hakios27-ufsB.img)
  INF popsiclePkg/Binaries/UFSDxe/UFSDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/CmdDbDxe/CmdDbDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/PwrUtilsDxe/PwrUtilsDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/RpmhDxe/RpmhDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/NpaDxe/NpaDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/ULogDxe/ULogDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/MailboxDxe/MailboxDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/QcomScmiDxe/QcomScmiDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/VcsDxe/VcsDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/ClockDxe/ClockDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/SPMIDxe/SPMIDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/ICBDxe/ICBDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/SmemDxe/SmemDxe.inf
  INF MdeModulePkg/Universal/BdsDxe/BdsDxe.inf

  INF Binaries/popsicle/QcomPkg/Drivers/RscDxe/RscDxe.inf

  INF EmbeddedPkg/SimpleTextInOutSerial/SimpleTextInOutSerial.inf
  INF MdeModulePkg/Universal/PrintDxe/PrintDxe.inf
  INF MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  INF MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  INF MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  INF Binaries/popsicle/QcomPkg/Drivers/CPRDxe/CPRDxe.inf
!endif
  INF Binaries/popsicle/QcomPkg/Drivers/SdccDxe/SdccDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/FeatureEnablerDxe/FeatureEnablerDxe.inf

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  INF Binaries/popsicle/QcomPkg/Drivers/DisplayDxe/DisplayDxe.inf
!else
  INF SiliciumPkg/Drivers/SimpleFbDxe/SimpleFbDxe.inf
!endif

  INF Binaries/popsicle/QcomPkg/Drivers/ButtonsDxe/ButtonsDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/ChargerExDxe/ChargerExDxe.inf
  INF Binaries/popsicle/MiPkg/Protocol/MiToken/MiTokenDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/OcdtDxe/OplusProject.inf
  INF Binaries/popsicle/QcomPkg/Drivers/IPCCDxe/IPCCDxe.inf
  #INF Binaries/popsicle/QcomPkg/Drivers/GLinkDxe/GLinkDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/PmicGlinkDxe/PmicGlinkSoccpDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/QcomChargerDxe/QcomChargerDxeLAGio.inf
  INF Binaries/popsicle/QcomPkg/Drivers/UsbPwrCtrlDxe/UsbPwrCtrlDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/TsensDxe/TsensDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/DDRInfoDxe/DDRInfoDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/UsbfnDwc3Dxe/UsbfnDwc3Dxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/XhciPciEmulationDxe/XhciPciEmulationDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/XhciDxe/XhciDxe.inf

  INF MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf

  INF Binaries/popsicle/QcomPkg/Drivers/UsbMsdDxe/UsbMsdDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/UsbDeviceDxe/UsbDeviceDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/UsbInitDxe/UsbInitDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/UCDxe/UCDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/RNGDxe/RngDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/PILDxe/PILDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/PILProxyDxe/PILProxyDxe.inf
  INF Binaries/popsicle/QcomPkg/Drivers/SPSSDxe/SPSSDxe.inf
