# ios-hyper

[English](README.md) · 中文

在**小米 17 Pro Max**（*POPSICLE*，第五代骁龙 8 至尊版）上运行 iOS 27，与澎湃OS（HyperOS）共存。开机时手机上的启动菜单
让你选择进入哪一个：澎湃OS 保持原样，iOS 运行在它自己的一块存储空间里。

本项目基于 Apple 开源的 XNU 内核，加上在高通手机上运行 Darwin 所需的一切，以及许多其他开源项目：
[NOTICE.md](NOTICE.md) 列出了所有项目及其作者。

**本仓库不包含任何 Apple、小米或高通的文件。** 所有内容都在你自己的电脑上，用你自己已有的文件构建：Apple 的 iOS
固件（IPSW），以及你自己手机上的固件（由脚本从手机上复制下来）。

> 这是一个实验性的非官方项目，需要已解锁的 Bootloader 和 root 权限。你随时可以回到原来的澎湃OS（见指南），
> 但风险需自行承担。

> **已在澎湃OS 3（OS3.0.319.0）和澎湃OS 4（OS4.0.8.0、OS4.0.10.0）上测试。** 其他版本的表现可能不同。如果你无法在自己的手机上安装，
> 请[提交 issue](https://github.com/melvincarroz/ios-hyper/issues/new?template=bug.yml)，
> 写明你的澎湃OS 完整版本号（设置 > 我的设备）以及卡在哪一步：脚本报错（附上报错文字）、没有出现启动菜单、出现菜单但 iOS
> 启动不了，或者直接回到了澎湃OS。

## 从这里开始

**[分步指南](Documentation/ios-hyper-guide.md)**（目前只有英文版）：需要准备什么、如何构建、如何安装、如何撤销。

**Windows 用户可以使用一键安装程序：** 下载本项目（**Code > Download ZIP**），解压后双击
`tools\ios-hyper\windows\ios-hyper.cmd`。它会检查电脑和手机、从 Apple 下载 iOS、完成构建，并在每个会写入手机的步骤之前询问你。
程序支持中文。
该程序是新的：构建部分已在全新的 Ubuntu 上测试，写入手机的步骤尚未在真机上通过本程序测试，请先备份。

简要步骤：

```sh
tools/ios-hyper/phone/pull-phone.sh ~/ios-hyper-phone      # 复制你手机上的文件（手机在澎湃OS 中，只读）
echo "IPSW=$HOME/iPhone12,1_27.0_24A437_Restore.ipsw" >  ios-hyper.conf
echo "PHONE_PULL=$HOME/ios-hyper-phone"              >> ios-hyper.conf
./ios-hyper-build.sh                                       # 其余的一切都会自动下载并构建
```

## 可用功能

以下每一项都已在开发者的手机上验证过。

| 功能 | |
|---|---|
| 启动 | 开机时的启动菜单：澎湃OS、iOS、重启、关机；音量上下键移动，电源键确认。无需电脑：iOS 可以脱离数据线独立启动和运行。澎湃OS 保持原样 |
| 安装 | iOS 系统以 Android DSU 镜像的形式存放在手机自身的存储中（64、128 或 256 GB，取自澎湃OS 的可用空间）：在澎湃OS 中安装（`gsi_tool`，需 root），无需重新分区，用 `gsi_tool wipe` 即可删除。iOS 的数据（App、照片、设置）在重启后保留 |
| 显示 | 120 Hz；显示引擎直接读取 iOS 的画面，无需处理器复制；屏幕旋转。手机以 iPhone 18 Pro Max（iPhone19,3）的身份运行：灵动岛、屏幕圆角、状态栏布局 |
| 亮度 | 控制中心和设置中的亮度滑块可调节屏幕的实际亮度 |
| 光线传感器 | 根据手机的环境光传感器自动调节亮度 |
| 触摸屏 | 多点触控 |
| 音量键 / 电源键 | 音量加和音量减；电源键锁定和唤醒手机，并在启动菜单中确认选择 |
| 振动 / 触感反馈 | 振动马达：振动和触感反馈 |
| 手电筒 | 亮度可调；可从控制中心或锁定屏幕打开 |
| 背屏 | 手机背面的第二块屏幕：正在播放（音乐）、计时器、时钟、充电；控制中心中的按钮（轻点：开/关，长按：亮度）；背屏上的触控手势。可将主屏幕镜像到背屏用于游戏，默认关闭（`rear_mirror=2`） |
| 低电量模式 | iOS 的开关（设置 > 电池）会降低处理器和 GPU 的速度，并让两个最快的核心休息 |
| 图形 | Adreno 840 通过 Mesa 的 Turnip（Vulkan）驱动：iOS 的界面和 App 使用 Metal 绘制；OpenGL ES 的 App 和游戏通过 Mesa 的 zink 运行 |
| Wi-Fi | 手机的 WCN7880 通过 Linux 的 ath12k 驱动和 UniXNU 的 Peach 核心工作：Wi-Fi 芯片重置后会自动连接已保存的网络 |
| 蓝牙 | 配对；镜像；连接耳机和音箱播放音频 |
| 通话 | VoLTE：呼入和呼出电话、接听、挂断、免提 |
| 蜂窝网络 | 移动数据（5G/LTE）；通过“信息”收发短信；“设置”中的“蜂窝网络”和“个人热点” |
| 声音 | 两个扬声器均可工作；麦克风可用 |
| 相机 | 前置摄像头和三颗后置摄像头（广角、超广角和长焦，根据变焦倍数自动切换），使用本项目自己实现的 ISP（图像信号处理） |
| 锁屏密码 | 锁定屏幕的密码 |
| 面容 ID | 在“设置”中录入面容，并用前置摄像头解锁锁定屏幕 |
| 传感器 | 屏幕旋转、距离感应（贴近耳朵时熄屏）、抬起唤醒、指南针、运动 |
| GPS | 调制解调器的 GPS，接入 iOS 的定位服务，所有 App 均可使用 |
| 视频 | 通过软件解码（FFmpeg）播放 H.264 和 HEVC 视频 |
| 文件 | “文件” App，支持持久存储（“我的 iPhone”）和“最近删除” |
| App | 已解密的 IPA 可直接安装：在主屏幕编辑模式（图标抖动时）中有安装选项 |
| App Store | Apple 官方的 App Store，可用你的 Apple 账户正常下载和安装 App。需要一个注册文件（enrollment snapshot，见指南） |
| iCloud | 通过本地 USB 桥接，借助机主的 Mac 连接 Apple 账户，在“设置”中进行原生 iCloud 登录 |

## 游戏

iOS 游戏使用 Metal 或 OpenGL ES 绘制。在这台手机上，两者最终都通过 Mesa 的 Turnip（Vulkan）运行在 Adreno 840 上：
Metal 经由 metal2vulkan，OpenGL ES 经由 zink。以下四款游戏都能以各自的默认帧率流畅运行。

| **几何冲刺（Geometry Dash）** · OpenGL ES | **我的世界（Minecraft）** · OpenGL ES |
|---|---|
| <img src="Documentation/screenshots/games/geometry-dash.jpg" width="420" alt="几何冲刺"> | <img src="Documentation/screenshots/games/minecraft.jpg" width="420" alt="我的世界"> |

| **原神（Genshin Impact）** · Metal | **使命召唤手游（Call of Duty: Mobile）** · Metal |
|---|---|
| <img src="Documentation/screenshots/games/genshin-impact.jpg" width="420" alt="原神"> | <img src="Documentation/screenshots/games/call-of-duty.jpg" width="420" alt="使命召唤手游"> |

## 尚未支持

- Siri 和 Apple 智能。
- iOS 运行时通过 USB 连接电脑。
- 电池电量百分比是根据电池电压估算的（充电状态和数据线插拔显示正确）。
- 计步器、NFC 读卡器。
- 隔空投送、CarPlay
- 触控 ID
- 双卡

## 目录结构

本仓库沿用 HakiOS 的目录树（[Documentation/hakios.md](Documentation/hakios.md) 有详细说明），以下是本移植新增的部分：

| 路径 | 内容 |
|---|---|
| `ios-hyper-build.sh` | 唯一的构建命令 |
| `tools/ios-hyper/` | 启动镜像工具（`mkbase.py`、`mkrecovery.py`、`mkavbfooter.py`）；`phone/`：在手机上或配合手机运行的脚本 |
| `external/` | 外部项目的构建配方，每个项目都按固定版本下载并打上我们的补丁（[external/README.md](external/README.md)） |
| `uefi/` | 手机的 UEFI：Project Silicium 的 Mu-Silicium，加上本移植的设备包和补丁 |
| `arch/arm64/boot/dts/popsicle/` | 手机的设备包 |
| `drivers/board/` | 手机的驱动（显示、GPU、触控、Wi-Fi、调制解调器、音频、相机、传感器） |
