# MYNOVA-SmartPower v2 / v2.2.2 升级、烧录与 Home Assistant 集成指南

本文档面向 **MYNOVA-SmartPower v2.2.2（三槽真·不死 Boot、双语 OLED 与免串口诊断版）**，全面涵盖核心升级特性、**8MB / 16MB 双 Flash** 三槽分区编译与烧录方法、**Flipper Zero / USB-TTL 硬件接线与安全须知**、**OLED 双按键与防烧屏息屏操作**、**Home Assistant MQTT 自动发现集成**、**弱 WiFi 环境调优**、**v2.1+ Mesh 漫游与软安全保护进阶特性**，以及 **v2.2 三槽真·不死 Boot（`factory` + `ota_0` + `ota_1`）与免拆壳硬件强进救援指南**。

> 适用硬件：基于 `ESP32-S3-WROOM-1-N8`（8MB Flash）或 `ESP32-S3-WROOM-1-N16`（16MB Flash）的 MYNOVA-SmartPower Dell 服务器电源智能取电盒（兼容 F495E / E495E / E750E / F750E / D750E / E1100E / L1100E / D2000E 等 PMBus 电源）。

---

## 目录

1. [v2 / v2.2.0 升级总览（v2.2.0 vs v1）](#1-v2--v220-升级总览v220-vs-v1)
2. [8MB vs 16MB 编译与烧录指南](#2-8mb-vs-16mb-编译与烧录指南)
3. [硬件串口烧录与 Flipper Zero 实战指南](#3-硬件串口烧录与-flipper-zero-实战指南)
4. [OLED 双按键操作与防烧屏息屏指南](#4-oled-双按键操作与防烧屏息屏指南)
5. [Home Assistant 集成指南（MQTT Auto-Discovery）](#5-home-assistant-集成指南mqtt-auto-discovery)
6. [弱 WiFi 环境最佳实践](#6-弱-wifi-环境最佳实践)
7. [v2.1 / v2.1.1 进阶特性详解](#7-v21--v211-进阶特性详解)
8. [三槽真·不死 Boot 与免拆壳救援指南](#8-三槽真不死-boot-与免拆壳救援指南)

---

## 1. v2 / v2.2.0 升级总览（v2.2.0 vs v1）

v2.2.0 基于 **PlatformIO + ESP32 Arduino Core 3.x / 纯 ESP-IDF 6.x** 双工程融合构建，保留全部既有硬件引脚与 Dell PMBus 协议兼容性的同时，在 v2.1.1 安全加固基础上全新引入 **三槽真·不死 Boot（`factory` + `ota_0` + `ota_1`）与定制 `GPIO4` 硬件强进 Bootloader**，彻底实现「一次有线刷入、终生免拆壳」：

| 维度 | v1（旧版） | v2.2.2（三槽不死 Boot + 双语免串口版） |
| --- | --- | --- |
| **OLED 界面** | 静态硬编码页面、无节流全帧狂刷、纯白反显色块 | **Astra / WouoUI 风格非线性缓动动画**（30–60 FPS 过渡、空闲 1–2 Hz 脏刷新）、**默认简体中文 / 英文双语可切**（内置 `wqy12` GB2312 全字库）、**5 页仪表盘**（主输出 + 真实额定负载条、60 点功率曲线 + 会话 Wh/峰值、输入温控风扇、网络/Mesh BSSID、**第 5 页按键指引速查**）+ 顶部常驻操作提示的滑动菜单（`SET选>下 长按退`，**`SET` 三击防误触开关 12V**） |
| **息屏与防烧屏** | 默认 100% 亮度常亮，无息屏能力，24/7 待机极易烧屏 | **4 状态电源状态机**（`ACTIVE → DIM → SCREENSAVER → SLEEP`）、`0xAE` 硬件关屏停 I2C、60s 1px 像素微移（Orbiting）、夜间模式、默认 65% 亮度 |
| **Web UI 与免串口诊断** | Vue + Vuetify SPA，**918 KB / 7 个请求**（LittleFS/SPIFFS），弱网加载失败或白屏 | **29.70 KB 单文件 Gzipped PROGMEM 内嵌网页**（1 个请求、缩小 **~31×**），**默认白话简体中文** + 顶栏 **`中/EN`** 一键双语切换 + 全页操作引导与实体按键速查；新增 **WiFi 实时串口运行日志（12 KB 环形缓冲，支持 2 秒增量刷新/复制/下载）与 Flash CoreDump 崩溃现场回传（Backtrace + `.bin` 下载）**；SSE `/api/events` + 自动降级轮询 |
| **一机一名与 Mesh WiFi** | 固定 `mynova`/`MYNOVA` 易冲突；单次扫描易卡死远端弱节点 | **按硬件 eFuse MAC 自动生成唯一 SN 名称**（`mynova-<sn>.local` / 热点 `MYNOVA-<SN>` / HA 设备名），多台同网零冲突；**三层 Mesh 智能漫游**（802.11k/v + 最强 BSSID 优选 + 迟滞/冷却自动切换）+ 按 BSSID 扫描（点选自动启用家庭 WiFi）与节点锁定 |
| **Home Assistant** | 不支持 | **原生 ESP-IDF MQTT + HA Auto-Discovery**，LWT 离线检测、HA 重启自动重发配置、**38 个开箱实体**（含安全锁存/解锁、Arm-then-Cutoff、额定功率、会话 Wh/峰值与 Mesh BSSID/信道）+ Energy Dashboard |
| **安全保护与黑匣子** | 仅被动读取，无软保护、无故障锁存、无日志 | **软件级 OCP/OPP/OTP/UVP + 风扇停转断电**（200ms 3 采样复检 + 浪涌消隐 + 全路径故障锁存与 NVS 掉电保持）、**重启 / OTA / 进救援 / 恢复出厂前自动有序安全切断 12V 输出**、**Arm-then-Cutoff 先工作后回落断电**、**32 条黑匣子事件日志**（断电保留最后跳闸/关机记录） |
| **三槽真·不死 Boot（v2.2）** | 无救援分区，一旦变砖必须拆壳接 2.0mm 串口救砖 | **定制 `GPIO4` 5 秒长按硬件强进 Bootloader + `1.25 MB` 只读不可变 `factory` 救援固件**（仅清 `otadata`，**完整保留 NVS WiFi/电量**）+ 双 OTA 主槽（`app0`/`app1`）；救援模式**硬件锁死 12V 关闭（`GPIO6/7=LOW`）**，提供 `MYNOVA-Rescue`（`192.168.4.1`）弱网断点续传刷机、槽位切换、NVS 排障清空与右键 3 秒物理退出 |
| **固件升级（OTA）** | 仅预留分区，无 OTA 代码，每次升级需拆壳接串口 | **弱网分块断点续传 Web OTA**（纯 JS CRC32 + SHA-256，明文 HTTP 局域网/AP 零 `crypto.subtle` 依赖；前端与固件双重校验 `*_ota.bin` 镜像头拒绝误刷 `*_factory.bin`；带电开机状态触发安全断电确认提示；弱网 `< -78 dBm` 自动降为 `8 KB` 分块、每块 8 次指数退避重试与 `409` 偏移同步、支持暂停/继续/取消/跨刷新续传、写完后全片 Flash SHA-256 校验）+ **15 秒健康运行自动回滚**（待验证窗口内禁止覆写回滚槽） |
| **PMBus 故障与风扇** | 未轮询 `STATUS_WORD`，`EIN/EOUT` 读取有 Bug，风扇易被 PSU 复原 | 完整解析 `STATUS_WORD (0x79)` 与一键 `Clear Faults`、软件积分 `kWh`/电费 + 额定功率自动识别（`0xA7`/`0xA6`/型号回退）+ **风扇周期保活与 3 点温控曲线** |
| **Flash 兼容性** | Arduino IDE 手动切换分区 | PlatformIO 原生支持 **`esp32s3_8mb` 与 `esp32s3_16mb`**，单文件 `*_factory.bin` 一体打包「定制 Bootloader + `factory` 救援固件 + `app0` 主固件」，并同步产出 `*_ota.bin`，CI 自动构建验证发布 |
| **核心稳定性修复** | ISR 阻塞写队列、`baidu.com` 阻塞联网检测、分片 HTTP Body 截断、`weekDays==0` 死循环、明文密码回传、NVS 孤儿键 | FreeRTOS 独立按键任务、异步 SNTP、分片 Body 重组、任务看门狗 `esp_task_wdt`、可选 HTTP Basic Auth、版本化 NVS（v1→v2 无损迁移）+ 配置 JSON 一键备份恢复 |

---

## 2. 8MB vs 16MB 编译与烧录指南

### 2.1 确认你的 Flash 容量

MYNOVA-SmartPower 常见两个模组版本，**请务必选择与硬件匹配的固件**：

- **`ESP32-S3-WROOM-1-N8`** → 选择 **`esp32s3_8mb`**（三槽分区表 [`partitions/v2_8mb.csv`](../partitions/v2_8mb.csv)：`1.25 MB` 不可变 `factory` 救援分区 + 双 `3.31 MB` OTA 分区 `app0`/`app1` + `nvs` + `otadata` + `64 KB coredump`）
- **`ESP32-S3-WROOM-1-N16`** → 选择 **`esp32s3_16mb`**（三槽分区表 [`partitions/v2_16mb.csv`](../partitions/v2_16mb.csv)：`1.25 MB` 不可变 `factory` 救援分区 + 双 `7.31 MB` OTA 分区 `app0`/`app1` + `nvs` + `otadata` + `64 KB coredump`）

> v2 的主系统与救援 Web UI 均以 Gzipped PROGMEM 直接编入固件镜像，**不再需要 LittleFS/SPIFFS 分区**，因此单个 `*_factory.bin` 即可完成「定制不死 Bootloader + 三槽分区表 + 不可变救援固件 + 主系统固件」全部烧录。

不确定模组容量时，连接串口后执行以下命令读取芯片 Flash ID：

```bash
esptool.py --chip esp32s3 --port <串口> flash_id
```

在输出中查看 `Detected flash size: 8MB` 或 `16MB`。

### 2.2 本地编译命令（PlatformIO）

环境要求：Python 3.10+、PlatformIO（`pip install platformio`）。

```bash
# 1. （可选）仅当你修改了 web/ 或 rescue/web/ 下的前端代码时，重新打包内嵌头文件
python3 -B scripts/build_web.py
python3 -B rescue/scripts/gen_web_asset.py

# 2. 编译不死 Boot 定制 GPIO4 Bootloader 与 factory 救援固件（8MB & 16MB）
python3 -m platformio run -d rescue -e esp32s3_rescue_8mb -e esp32s3_rescue_16mb

# 3. 编译主固件并自动打包三槽一体 *_factory.bin 与 *_ota.bin
#    （若跳过了第 2 步，scripts/merge_bin.py 也会自动构建缺失的 rescue/ 目标）
python3 -m platformio run -e esp32s3_8mb -e esp32s3_16mb
```

编译完成后，构建后脚本 [`scripts/merge_bin.py`](../scripts/merge_bin.py) 会自动在 `.pio/build/<env>/` 下生成两类镜像（也可直接从 GitHub Actions / Releases 下载）：

### 2.3 `*_factory.bin` 与 `*_ota.bin` 的区别（重要！）

| 文件名 | 路径 / 来源 | 包含内容 | 使用场景 |
| --- | --- | --- | --- |
| `mynova_v2_esp32s3_8mb_factory.bin`<br>`mynova_v2_esp32s3_16mb_factory.bin` | `.pio/build/<env>/` 或 Release / CI 产物 | **五合一完整三槽镜像**：`定制 GPIO4 Bootloader (0x0000)` + `三槽分区表 (0x8000)` + `boot_app0 (0xe000, ota_seq=1)` + `不可变 factory 救援固件 (0x10000)` + `主系统固件 app0 (0x150000)` | **首次有线串口烧录**、从 v1 或旧版 2 分区 v2.0/v2.1.x 升级至 3 分区 v2.2.0 时，**烧录到 `0x0` 偏移地址**（首次上电直进主系统，同时永久写入不死 Boot） |
| `mynova_v2_esp32s3_8mb_ota.bin`<br>`mynova_v2_esp32s3_16mb_ota.bin` | `.pio/build/<env>/` 或 Release / CI 产物 | 仅主应用程序镜像（`app0` / `app1`） | **刷入 v2.2.0 之后的日常无线升级与救援重刷**，在主系统 **系统与 OTA → Web OTA 固件升级** 或 **`MYNOVA-Rescue`**（`192.168.4.1`）页面上传 |

> **⚠️ 从旧版 2 分区 v2.0 / v2.1.x 升级到 3 分区 v2.2.0 必读**：
> - 由于 v2.2.0 将分区表由 2 槽（`app0`/`app1`）升级为 **3 槽真·不死架构（`factory` + `app0` + `app1`）**，并替换了支持面板左键 `SET`（`GPIO4`）5 秒强进的定制 Bootloader，而 Web OTA 无法在线改写 Bootloader 与分区表，**从 v2.0 / v2.1.x 升级到 v2.2.0 需要执行 1 次有线串口烧录（将 `*_factory.bin` 烧录到 `0x0`）**；
> - **完成这一次烧录后，不死 Boot 永久驻留 `factory` 分区，此后终生无需再拆壳接串口！**（建议升级前先在旧版 v2.1.x 的「系统与 OTA → 导出配置 JSON」留存备份）。

> **切勿混用**：
> - **不要**把 `*_ota.bin` 烧录到串口 `0x0`（缺少 Bootloader 和分区表，无法启动）。
> - **不要**把 `*_factory.bin` 上传到 Web OTA 或 `MYNOVA-Rescue` 页面（OTA 接口仅接受纯应用分区镜像；主系统与救援端的前后端均会自动校验 `0xE9` + `ESP_APP_DESC` 魔数 `0xABCD5432` 并拦截误选的 `*_factory.bin`）。

### 2.4 首次有线烧录命令示例

**使用 `esptool.py`（推荐，跨平台）：**

```bash
# 8MB 版本（N8）
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --before no_reset -b 115200 \
  write_flash --flash_mode dio --flash_freq 80m --flash_size 8MB \
  0x0 mynova_v2_esp32s3_8mb_factory.bin

# 16MB 版本（N16）
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --before no_reset -b 115200 \
  write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x0 mynova_v2_esp32s3_16mb_factory.bin
```

> - 烧录完成复位后，因镜像在 `0xe000` 内置了 `ota_seq=1` 的 `boot_app0.bin`，设备会**直接启动进入 v2.2.0 主系统（`app0 @ 0x150000`）**，同时不可变不死救援固件已永久写入 `factory @ 0x10000`（详见 [第 8 节](#8-三槽真不死-boot-与免拆壳救援指南)）。
> - Windows 串口名通常为 `COMx`，Linux 为 `/dev/ttyACM0` 或 `/dev/ttyUSB0`，macOS 为 `/dev/cu.usbmodem*` 或 `/dev/cu.usbserial*`。
> - 若使用乐鑫官方 **Flash Download Tool**（Windows）：选择芯片 `ESP32-S3` → 勾选对应的 `*_factory.bin` → 偏移地址填 **`0x0`** → **不要勾选 `DoNotChgBin`** → 波特率选 `115200` 或 `460800` → 点击 `START`。

### 2.5 后续 Web OTA 弱网断点续传升级与自动回滚

刷入 v2 后，日常升级不再需要拆开外壳，即使在 `-80 dBm` 弱 WiFi 环境下也可稳定完成无线升级：

1. 浏览器访问 `http://mynova.local` 或设备局域网 IP（Web 界面默认简体中文，可在顶栏点击 **`中/EN`** 切换中英文），切换到 **系统与 OTA** 标签页；
2. 若上次升级因断网中断，页面会自动提示未完成的断点续传进度（支持点击**清除断点**重置，或重新选择同一 `.bin` 文件自动续传）；
3. 在 **Web OTA 固件升级** 区域选择对应容量的 `mynova_v2_esp32s3_<8mb|16mb>_ota.bin` 并点击 **上传升级**：
   - **`*_ota.bin` 强校验防误刷**：上传前浏览器先检查文件头字节 `0x00 = 0xE9` 与 `0x20..0x23 = 0xABCD5432`（`ESP_APP_DESC_MAGIC_WORD`），若误选 `*_factory.bin` 会立即弹出错误提示并阻止上传；服务端写入首块及收尾校验同样校验应用描述魔数、芯片型号与 Flash 容量匹配；
   - **12V 安全断电确认与保护**：若点击上传时 12V 主输出处于开启状态，浏览器确认弹窗会醒目提示「OTA 完成重启前将自动安全切断 12V 输出」；实际完成校验准备重启前（以及手动重启 / 恢复出厂前），固件都会先按顺序安全关断 12V（`PS_ON_L → 20ms → PS_KILL_L`）并写入 `POWER_OFF` 黑匣子事件日志，避免带载硬重启冲击负载；
   - 浏览器内置纯 JS **CRC32 + SHA-256**（不依赖 HTTPS / `crypto.subtle`，明文 `http://` 局域网与 SoftAP 均可直接使用）；
   - 默认 `16 KB` 分块传输，当实时 WiFi `RSSI < -78 dBm` 时自动切换为 `8 KB` 小块；
   - 每块独立进行 IEEE CRC32 校验，超时或丢包自动执行最多 8 次指数退避重试（`1s → 2s → 4s → 6s`）及 `409` 偏移同步，传输期间支持 **暂停 / 继续 / 取消**（点击取消将有序终止服务端会话并立即恢复 Mesh 漫游）；
4. 全部分块写入完成后，ESP32-S3 会回读目标 OTA 分区并执行整包 **Flash SHA-256** 校验，校验通过后安全切断 12V 输出并自动重启进入新固件；
5. **防变砖回滚保护**：新固件启动后需健康运行满 **15 秒** 且 PMBus 任务正常工作后，才会调用 `esp_ota_mark_app_valid_cancel_rollback()` 确认生效（待验证的 15 秒窗口内，服务端会拒绝新的 OTA 请求以防止覆写回滚分区）；若新固件因异常在 15 秒内崩溃重启，Bootloader 会自动回滚至上一个可用版本。

---

## 3. 硬件串口烧录与 Flipper Zero 实战指南

### 3.1 硬件现实与首次拆壳说明

根据仓库原理图与 PCB 文件实测：
- 主板**没有**板载 USB 口，**没有** CH340/CP2102 转串口芯片，ESP32-S3 原生 USB 引脚（`IO19`/`IO20`）未引出；
- 主板**没有** DTR/RTS 双三极管自动下载电路，`BOOT (IO0)` 与 `EN` 直接引出到 6 孔串口头；
- 由于 v1 固件未实现 OTA，且旧版 2 分区 v2.0/v2.1.x 升级到 3 分区 v2.2.0 需一次性写入定制 Bootloader 与三槽分区表，**从 v1 / v2.0 / v2.1.x 升级到 v2.2.0 需有线串口烧录 `*_factory.bin`（`0x0`）1 次**——此后既可日常 Web OTA，又拥有永久驻留的不死 Boot 救援系统，**终生不再需要拆壳接串口**。

### 3.2 烧录接口位置与精确规格（注意 2.00mm 间距！）

拧开 3D 打印外壳顶盖螺丝，在 PCB（`100 × 37.5 mm`）**右侧边缘**（`X = 97.35 mm`，紧邻 ESP32-S3 模组）可看到 1×6P 烧录口：

- **封装与料号**：`PZ200V-11-06P`（`6PIN-2MM-UART`，立创料号 `C541860`）
- **精确尺寸**：**1×6P、`2.00mm` 间距**直插孔（孔径 `0.90mm`、焊盘 `1.40mm`）
- **⚠️ 特别提醒**：这是 **`2.00mm` 间距**，**不是**常见的 `2.54mm` 杜邦针间距！强行塞入 2.54mm 排针会错位。

PCB 丝印从上到下依次为 **`G B E R T V`**：

| 序号 | PCB 丝印 | 信号名 | 连接至 ESP32-S3 / 电路 | 说明 |
| :---: | :---: | --- | --- | --- |
| 1 | **`G`**（方形焊盘） | `GND` | 系统地 `GND` | 公共参考地，必接 |
| 2 | **`B`** | `BOOT` | `U2.27 (GPIO0)` | 拉低到 `G` 后复位可进入 ROM 下载模式 |
| 3 | **`E`** | `EN` | `U2.3 (EN)`（`10k` 上拉 + `1µF` 电容） | 短接 `G` 一次即硬件复位 |
| 4 | **`R`** | `RXD` | `U2.36 (RXD0)` | 主板接收脚，接烧录器 **`TX`** |
| 5 | **`T`** | `TXD` | `U2.37 (TXD0)` | 主板发送脚，接烧录器 **`RX`** |
| 6 | **`V`** | `VCC` | `VCC_3V3`（直连 `MT1470` 3.3V 输出与 OLED） | **见下方供电安全警告，插在 Dell 电源上时严禁连接！** |

```text
MYNOVA PCB 右侧 1×6P 2.00mm 烧录口（自上而下）：
  [■] G  (GND)   <--->  Flipper GND (Pin 8 / 11 / 18)
  (○) B  (BOOT)  ---->  进下载模式时临时短接到 G
  (○) E  (EN)    ---->  短触 G 一次执行复位
  (○) R  (RXD)   <----  Flipper Pin 13 (TX)
  (○) T  (TXD)   ---->  Flipper Pin 14 (RX)
  (○) V  (3.3V)  [!]    插在 Dell 电源上时切勿连接！
```

### 3.3 供电安全警告（必读）

> **🚨 严禁电源冲突！**
> 1. **绝对禁止在主板插着 Dell 电源并通电时，将 Flipper Zero 的 `Pin 9 (3V3)` 或 USB-TTL 的 `3V3` 接到主板的 `V (VCC)`！**
>    主板 `V` 脚直连板载 `MT1470` 3.3V 降压芯片输出端，两路 3.3V 并接产生倒灌电流，极易烧毁 Flipper Zero 或板载电源芯片。
> 2. **最推荐、最安全的供电方式**：将取电板插在 Dell 电源上并接通市电，保持主板处于 **待机（OFF）状态**。此时 Dell 电源仅向取电板输出隔离低压 `+12VSB`，经板载 `MT1470` 稳压提供干净的 3.3V（取电板 PCB 上无裸露市电高压）。**不要接烧录器的 `3V3` 脚**，仅连接 **`G (GND)`、`R (RXD)`、`T (TXD)`** 三根线即可安全烧录。
> 3. **离线裸板烧录（未插 Dell 电源时）**：可用 Flipper Zero `Pin 9 (3V3)` 或 3.3V USB-TTL 给主板 `V (VCC)` 供电（ESP32-S3 下载模式功耗约 30–60 mA）。请**先插稳接线再供电**，避免 `C4 (47µF)` 充电浪涌触发 Flipper 重启；**绝对不可接 Flipper `Pin 1 (5V)` 或 USB-TTL `5V`**，5V 会瞬间烧毁 ESP32-S3 与 OLED！

### 3.4 使用 Flipper Zero 作为烧录器（USB-UART Bridge）

Flipper Zero 原生支持 3.3V CMOS 电平的 `USB-UART Bridge`，可直接替代 USB-TTL 烧录器：

1. **接线**（交叉收发 + 共地）：
   - Flipper **Pin 13 (`TX`)** → 主板 **`R` (`RXD`)**
   - Flipper **Pin 14 (`RX`)** → 主板 **`T` (`TXD`)**
   - Flipper **Pin 8 / 11 / 18 (`GND`)** → 主板 **`G` (`GND`)**
   - 供电请严格遵循 [3.3 供电安全警告](#33-供电安全警告必读)（推荐由 Dell 电源待机供电，不接 `V` 脚）。
2. **设置 Flipper Zero**：
   - 使用支持**数据传输**的 USB-C 线将 Flipper 连接电脑；
   - 在 Flipper 上打开：`GPIO → USB-UART Bridge`；
   - 确认配置：`UART Pins: 13,14`，`Baudrate: Host`。
3. **手动进入 ESP32-S3 ROM 下载模式**：
   - 用一根杜邦线把主板 **`B (BOOT)` 短接到 `G (GND)` 并保持不松手**；
   - 用另一根线**轻触一下 `E (EN)` 到 `G (GND)` 后松开**（或在保持 `B-G` 短接时重新给主板通电）；
   - 松开 `B (BOOT)`，芯片已停留在串口下载模式。
4. **电脑执行烧录**：
   - 使用 [2.4 节](#24-首次有线烧录命令示例) 中的 `esptool.py` 命令，务必携带 **`--before no_reset`**，波特率建议 **`115200`** 或 **`460800`**（不要使用 `1152000`，Flipper 软桥接超高波特率容易丢包失败）。
5. **复位运行新固件**：
   - 烧录提示 `Hash of data verified.` 完成后，轻触一次 `E (EN)` 到 `G (GND)`（或重新上电），OLED 亮起即表示升级成功。

### 3.5 烧录配件选购清单（按方案二选一）

#### 方案 A：利用手头 Flipper Zero（最省钱，约 ¥10–25）
拆开顶盖先确认主板 `UART` 6 孔是否已焊排针：
- **情况 1（最常见）：主板是空焊盘过孔（未焊排针）**
  - **2.0mm 间距 1×6P 烧录探针 / 弹簧夹子**（后端引出 2.54mm 排针或杜邦线，免焊接，约 ¥10–20）；
  - **2.54mm 公对母杜邦线**若干（Flipper 顶部 GPIO 为 2.54mm 母座，插 Flipper 端需为**公头**；多留 2 根用于短接 `BOOT`/`EN`，约 ¥3–5）。
  - *（有电烙铁也可直接焊一排 **2.0mm 1×6P 排针** + 买一根 **2.0mm 6P 母转 2.54mm 公杜邦线**，总计约 ¥6。）*
- **情况 2：主板已焊好 2.0mm 6P 排针**
  - **2.0mm 6P 母头转 2.54mm 公头杜邦线**（或 6 根 2.0mm 单孔母转 2.54mm 公跳线，约 ¥5–10）+ 1–2 根用于短接 `BOOT`/`EN`。
- 确认手头 USB-C 线支持**数据传输**（纯充电线电脑无法识别虚拟串口）。

#### 方案 B：购买独立串口烧录器（最省心，约 ¥15–35）
- **一键自动下载推荐**：搜索 **「ESP32 自动下载器（3.3V，CH340C / CP2102 / FT232，带 6P DTR/RTS 自动下载电路）」+「2.0mm 间距 1×6P 烧录探针（后端杜邦可调线序）」**，按 `G-B-E-R-T-V` 一一对应接入即可免手按进入下载模式。
- **平价替代**：任意 **3.3V** USB-TTL 模块（确认电平跳线为 **3.3V 而非 5V**）+ 上述 2.0mm 1×6P 烧录探针或转接线，按 3.4 节手动短接 `BOOT+EN` 烧录。

### 3.6 WiFi 天线 PCB 硬件现状与 IPEX 改装说明

经核查仓库 PCB Gerber 四层铺铜文件（`GTL`/`G1`/`G2`/`GBL`）：
- 原版 PCB 在 `ESP32-S3-WROOM-1` 板载 PCB 天线区域（`X=75.7~93.2mm, Y=27.7~35.2mm`）下方**四层全部满铺了 GND 铜皮、未做净空区挖空**，再叠加紧贴 Dell 电源金属外壳，造成严重的射频衰减；
- 原版 PCB 上**无外置天线焊盘、无 IPEX 座、无 0Ω 天线切换电阻**。
- **硬件改善选项**：
  - 若你购买的成品板卖家已换成 `ESP32-S3-WROOM-1U`（尾部无 PCB 蛇形天线、自带 IPEX 1 代座）但未接天线，只需补买一根 **2.4GHz IPEX 1 代外置天线** 扣上即可；
  - 若为常规 `WROOM-1` 板载天线版本且安装位置信号极差，进阶玩家可用热风枪将其替换为同封装的 **`ESP32-S3-WROOM-1U-N16`（或 `-N8`）+ 2.4GHz IPEX 1 代外置天线**，并将天线引出到 3D 打印外壳外部。

---

## 4. OLED 双按键操作与防烧屏息屏指南

### 4.1 按键定义与操作速查表

主板配备两颗轻触按键：左键 **`Left (SET)` = `GPIO4`**，右键 **`Right (>)` = `GPIO5`**。

| 当前屏幕状态 | 按键操作 | 触发行为 |
| --- | --- | --- |
| **息屏 / 调暗 / 屏保**<br>(`SLEEP` / `DIM` / `SCREENSAVER`) | **任意键单击 / 双击 / 长按** | **仅唤醒屏幕并吞掉本次按键事件**（防止盲按误开关 12V 主输出） |
| **亮屏主页 (`ACTIVE`)** | `Right (>)` **单击** | 依次切换 **5 个监控与指引页面**（平滑水平滑动动画，第 5 页为完整按键指引） |
| **亮屏主页 (`ACTIVE`)** | `Right (>)` **双击** | **立即手动息屏**（快速进入 `SLEEP`；息屏状态下按任意键唤醒） |
| **亮屏主页 (`ACTIVE`)** | `Right (>)` **长按（≥1 秒）** | 非 Page 0 时快速返回 **Page 0**；已在 Page 0 时进入 **设置菜单** |
| **亮屏主页 (`ACTIVE`)** | `Left (SET)` **连续按 3 次** | **三步防误触开关机确认**：3 秒内连续按 3 下（实时提示 `再按2次 → 再按1次` 并锁存开关方向），防止单/双击误切 12V 主输出 |
| **亮屏主页 (`ACTIVE`)** | `Left (SET)` **长按（≥1 秒）** | 进入 **设置菜单**（顶部常驻 `SET选>下 长按退` 引导；安全锁存状态下自动定位到 **`解除安全锁存!`**） |
| **设置菜单中** | `Right (>)` **单击** | 向下移动高亮选项（平滑弹性缓动） |
| **设置菜单中** | `Right (>)` **双击** | **立即手动息屏**（快速进入 `SLEEP`） |
| **设置菜单中** | `Left (SET)` **单击** | 确认 / 切换当前选中项（电源、解除安全锁存、风扇转速、亮度、自动息屏、来电自启、家庭 WiFi 开关、设备热点开关、**`语言/Lang` 简体中文/EN 切换**、清故障、息屏、重启、进入不死救援） |
| **设置菜单中** | `Left (SET)` 或 `Right (>)` **长按（≥1 秒）** | 退出设置菜单并返回主页 |
| **主系统运行中（配网恢复）** | **`Left + Right` 双键同时长按 5 秒** | **强制开启主系统配网热点**（`MYNOVA-<SN>` / `MyNova123`，`10.0.10.1`），解决改错静态 IP 或 WiFi 失联问题 |
| **断电 / 终极救砖（不死 Boot）** | **拔市电 → 按住 `Left (SET)` 不放再插市电持续 5 秒** | **Bootloader 硬件强进不死救援模式**（仅清 `otadata`、**完整保留 NVS WiFi 与电量**，拉起 `MYNOVA-Rescue` @ `192.168.4.1`；救援内长按右键 `>` 3 秒可退出回主系统，详见 [第 8 节](#8-三槽真不死-boot-与免拆壳救援指南)） |

### 4.2 OLED 五大监控与指引页面

顶部常驻 10px 紧凑状态栏（左侧 `ON`/`STB`、`LOCK` 安全锁存闪烁徽标、`ARM` / `A-Xm` 先工作后回落徽标或倒计时 `T-xxm`，中间故障徽标或 5 页圆点，右侧 MQTT/HA 标识 + WiFi 信号格 / `AP` 标记）：

- **Page 0 — 主输出仪表盘**：大号 `V_out` 与 `W_out`、`I_out`、转换效率 `Eff%`、**按电源真实额定功率 (`ratedPowerW`) 缩放的负载进度条**；待机时切换为极简低像素待机界面并提示 `3次SET开机 长按菜单`，若处于安全保护锁存状态则显示 1px 线框锁存告警及跳闸原因；
- **Page 1 — 实时功率曲线**：60 点滚动 `W_out` 自动量程折线图（Sparkline）、当前 / **本次会话峰值功率 (`Peak W`)** 与 **本次会话电量 (`sessionWh`)**；
- **Page 2 — AC 输入与温控风扇**：`V_in`、`I_in`、`W_in`、三路温度 `T1/T2/T3`、风扇转速 RPM + 时间基准旋转图标、本次开机运行时长；
- **Page 3 — 网络与 Home Assistant 状态**：当前家庭 WiFi 名称与 IP、**Mesh 节点信道与 BSSID 尾段（如 `Ch6 ..EE:FF -62dB`）**、热点名称 / `.local` 主机名（支持 UTF-8 中文）、MQTT/HA 连接状态、固件版本与 Flash 容量；
- **Page 4 — 按键指引速查（双语）**：完整展示 `SET三击:开关12V输出`、`SET长按:打开设置菜单`、`>单击:切页 双击:息屏`、`双键5秒:强制开热点`，随时翻页即可查看。

### 4.3 4 状态防烧屏与自动息屏策略

OLED 供电直接取自 Dell PSU 24/7 常电 `+12VSB`，v2 内置完整的防烧屏状态机，所有参数均可在 Web UI **显示与息屏** 标签页或 Home Assistant 中调整：

```text
  [ACTIVE]  --(无操作 dimSec, 默认 30s)-->  [DIM]
      ^                                       |
      |                              (若开启 screensaver 且 PSU ON)
      |                                       v
   唤醒事件                            [SCREENSAVER]
(按键/负载突增/HA/Web)                        |
      |                     (PSU ON: offOnSec=180s / 待机: offStbSec=20s)
      |                                       v
      +----------------------------------  [SLEEP]  (SSD1306 0xAE 硬件关屏 + 0 Hz I2C)
```

- **默认亮度 65%**：兼顾清晰度与显著延长 0.96" OLED 发光寿命，并全面取消高占空比纯白反显色块；
- **1 像素周期微移（Orbiting）**：在 `ACTIVE` 状态下每 60 秒在 `[-1, 0, +1]` 像素范围内微移界面，分散边沿像素老化；
- **极暗屏保（`SCREENSAVER`）**：像素点亮占比 `<8%`，仅显示浮动迷你读数（如 `12.0V 45W`），每 15 秒随机变换位置；
- **彻底硬件息屏（`SLEEP`）**：通过 SSD1306 `0xAE` 命令彻底关断面板升压与显示并**暂停全部 OLED I2C 传输**；将 `offOnSec` 或 `offStbSec` 设为 `0` 可关闭对应状态的自动息屏；
- **负载变化自动唤醒（`wakeOnLoad`）**：默认开启，当输出功率变化持续 2 秒超过阈值（默认 `15W`）时自动唤醒屏幕；
- **夜间模式（`nightMode`）**：NTP 校时后，在设定时间段内（默认 `23:00–07:00`，支持跨午夜区间）强制使用极暗亮度并 15 秒快速息屏。

---

## 5. Home Assistant 集成指南（MQTT Auto-Discovery）

v2 内置基于 ESP-IDF 原生 `esp_mqtt_client` 的 Home Assistant MQTT 自动发现引擎：支持 **LWT（遗嘱离线状态）**、**QoS 1 控制指令** 以及监听 `homeassistant/status`（HA 重启后自动重新注册全部实体，无需人工干预）。

### 5.1 配置步骤

1. 确保 Home Assistant 已安装并运行 MQTT Broker（例如官方 **Mosquitto broker** Add-on），且已在 **设置 → 设备与服务** 中启用 **MQTT** 集成；
2. 浏览器打开 MYNOVA Web 界面（`http://mynova.local` 或设备 IP），进入 **网络与 HA** 标签页；
3. 在 **MQTT / Home Assistant** 区域填入：
   - **Enable MQTT**：开启
   - **Broker Host / Port**：你的 MQTT 服务器 IP 与端口（默认 `1883`）
   - **Username / Password**：MQTT 账号密码（如 Broker 启用了鉴权）
   - **Topic Prefix**：默认 `mynova`
   - **HA Auto-Discovery**：勾选开启，Discovery Prefix 保持默认 `homeassistant`
   - **Publish Interval**：默认 `5` 秒（电源开关、故障或按键变化会立即推送，不受此间隔限制）
4. 点击保存后，页面顶部状态栏会出现绿色 **`MQTT`** 徽标；
5. 打开 Home Assistant **设置 → 设备与服务 → MQTT → 设备**，数秒内即可看到自动发现的 **`MYNOVA SmartPower`** 设备（包含 Dell 电源制造商、型号、序列号、固件版本及一键直达设备 Web UI 的「访问设备」入口）。

### 5.2 自动发现实体完整清单

设备唯一标识 `device_id` 按 MAC 后 6 位生成（例如 `mynova_a1b2c3`），状态统一通过单条紧凑 JSON 主题 `<prefix>/<device_id>/state` 推送，在线状态为 `<prefix>/<device_id>/availability`（`online` / `offline`）：

| 域（Domain） | 实体后缀 | 功能说明 | 类别 / 单位 / 备注 |
| --- | --- | --- | --- |
| `switch` | `power` | 主 12V 电源总开关 | `device_class: outlet`（锁存状态下拒绝开机） |
| `switch` | `ac_auto_on` | 通市电自动开启 12V 输出 | `entity_category: config` |
| `switch` | `arm_cutoff` | *(v2.1)* 先工作后回落自动断电开关 | `entity_category: config` |
| `light` | `oled` | OLED 屏幕开关与亮度滑块 | 亮度范围 `0–100%`，`entity_category: config` |
| `number` | `screen_off_timeout` | 开机自动息屏时间 | `0–3600 s`（`0` = 永不息屏），`config` |
| `number` | `countdown` | 倒计时自动关机 | `0–1440 min`（`0` = 取消），`config` |
| `number` | `fan_speed` | 风扇目标转速百分比 | `0–100%`，默认禁用（Dell PSU 温控可能覆盖） |
| `sensor` | `vin` / `iin` / `win` | AC 输入电压 / 电流 / 功率 | `V` / `A` / `W` |
| `sensor` | `vout` / `iout` / `wout` | DC 12V 输出电压 / 电流 / 功率 | `V` / `A` / `W` |
| `sensor` | `eff` | 电源实时转换效率 | `%` |
| `sensor` | `kwh_in` / `kwh_out` | 累计输入 / 输出电量 | `kWh`，`energy` / `total_increasing`（支持能源面板） |
| `sensor` | `rated_power` | *(v2.1)* 电源额定输出功率 | `W`（`power`），`diagnostic` |
| `sensor` | `session_wh` / `peak_w` | *(v2.1)* 本次开机电量 / 峰值功率 | `Wh`（`energy`）/ `W`（`power`） |
| `sensor` | `temp1` / `temp2` / `temp3` | 电源三路温度传感器 | `°C` |
| `sensor` | `fan_rpm` | 风扇实时转速 | `RPM` |
| `sensor` | `run_sec` | 本次开机持续时长 | `s` |
| `sensor` | `countdown_rem` | 倒计时剩余秒数 | `s` |
| `sensor` | `arm_state` | *(v2.1)* Arm-then-Cutoff 当前状态 | `off` / `idle` / `armed` / `counting`，`diagnostic` |
| `sensor` | `safety_trip_reason` | *(v2.1)* 最近软件安全保护跳闸原因 | 文本字符串，`diagnostic` |
| `sensor` | `rssi` / `ip` | WiFi 信号强度 / 局域网 IP | `dBm`（`signal_strength`）/ `diagnostic` |
| `sensor` | `wifi_bssid` / `wifi_channel` | *(v2.1)* 当前连接 Mesh 节点 BSSID / 信道 | `diagnostic` |
| `binary_sensor` | `psu_online` | PMBus 电源在线状态 | `connectivity`，`diagnostic` |
| `binary_sensor` | `psu_fault` | PMBus 故障告警状态 | `problem`，`diagnostic` |
| `binary_sensor` | `safety_latched` | *(v2.1)* 软件安全保护锁存状态 | `problem`，`diagnostic` |
| `button` | `clear_faults` | 清除 PMBus 锁存故障 | `diagnostic` |
| `button` | `unlatch_safety` | *(v2.1)* 解除软件安全保护锁存 | `entity_category: config` |
| `button` | `wake_display` | 立即唤醒 OLED 屏幕 | `config` |
| `button` | `reboot` | 重启 ESP32-S3 控制器 | `restart`，`diagnostic` |

### 5.3 接入 Home Assistant Energy Dashboard（能源面板）

`kwh_in` 与 `kwh_out` 均已声明标准 `device_class: energy` 与 `state_class: total_increasing`，并带磨损均衡 NVS 持久化（断电或重启不丢累计值）：

1. 在 Home Assistant 中进入 **设置 → 仪表盘 → 能源（Energy）**；
2. 在 **单个设备（Individual devices）** 中点击 **添加设备**；
3. 选择 **`sensor.mynova_<id>_kwh_in`**（按市电输入计费，最贴近实际电表消耗），或同时添加 **`sensor.mynova_<id>_kwh_out`** 以对比观察 Dell 电源转换效率与待机损耗；
4. 若需清空累计电量，可在 Web UI **仪表盘 → 电量清零** 一键清零（HA 的 `total_increasing` 统计引擎会自动识别归零，不会造成历史图表尖峰）。

### 5.4 实用 Home Assistant 自动化示例

> 将下方示例中的 `mynova_a1b2c3` 与通知服务 `notify.mobile_app_your_phone` 替换为你自己的实体名即可直接使用。

#### 示例 1：人体存在传感器联动唤醒 / 熄灭 OLED 屏幕

有人靠近工作台时自动点亮 OLED 查看功率，无人离开后立即熄屏保护面板：

```yaml
alias: MYNOVA 工作台有人时唤醒 OLED，无人时息屏
mode: restart
triggers:
  - trigger: state
    entity_id: binary_sensor.desk_presence
    to: "on"
    id: present
  - trigger: state
    entity_id: binary_sensor.desk_presence
    to: "off"
    for:
      minutes: 2
    id: away
actions:
  - choose:
      - conditions:
          - condition: trigger
            id: present
        sequence:
          - action: button.press
            target:
              entity_id: button.mynova_a1b2c3_wake_display
      - conditions:
          - condition: trigger
            id: away
        sequence:
          - action: light.turn_off
            target:
              entity_id: light.mynova_a1b2c3_oled
```

#### 示例 2：PMBus 故障或电源离线时手机紧急推送告警

```yaml
alias: MYNOVA 电源故障或 PMBus 离线告警
mode: single
triggers:
  - trigger: state
    entity_id: binary_sensor.mynova_a1b2c3_psu_fault
    to: "on"
    id: fault
  - trigger: state
    entity_id: binary_sensor.mynova_a1b2c3_psu_online
    to: "off"
    for:
      seconds: 15
    id: offline
actions:
  - action: notify.mobile_app_your_phone
    data:
      title: "⚠️ MYNOVA 电源异常"
      message: >-
        {% if trigger.id == 'fault' %}
        检测到 PMBus 故障！当前输出 {{ states('sensor.mynova_a1b2c3_wout') }} W，
        温度 T1={{ states('sensor.mynova_a1b2c3_temp1') }}°C，风扇 {{ states('sensor.mynova_a1b2c3_fan_rpm') }} RPM。
        {% else %}
        Dell 电源 PMBus 通信离线超过 15 秒，请检查市电供电与接插件！
        {% endif %}
```

---

## 6. 弱 WiFi 环境最佳实践

由于 MYNOVA-SmartPower 原版 PCB 天线下方铺铜且紧贴 Dell 服务器电源金属壳体，在远离路由器或隔墙环境中往往处于 `-75 ~ -88 dBm` 的弱信号区。v2.2.0 已在底层内置 `WiFi.setSleep(false)`（关闭 Modem-Sleep 抖动）、指数退避自动重连、**三层 Mesh 智能漫游与 BSSID 锁定**、`25.74 KB`（`26,361 B`）单文件 Gzipped Web UI、弱网分块断点续传 Web OTA、SSE 断线自动降级轮询、原生 ESP-IDF MQTT 客户端以及满功率 `20 dBm` 独立 `MYNOVA-Rescue` 不死救援热点。配合以下配置可获得最佳稳定性：

### 6.1 软件与网络推荐配置

1. **配网成功后关闭 SoftAP（最关键）**
   - v1 强制长期运行 `WIFI_AP_STA` 双模，导致单射频链路频繁切换信道、丢包率激增；
   - v2 默认在 STA 连上路由器 **`300 秒`（`apAutoOffSec = 300`）后自动关闭 SoftAP**，切换为纯 `WIFI_STA` 模式；
   - 日常稳定后也可在 **网络与 HA** 页直接关闭 AP（如需重新配网，随时**双键同时长按 5 秒**即可唤出救援热点）。
2. **启用静态 IP（Static IP）**
   - 在 **网络与 HA** 页面开启 `静态 IP` 并固定 IP、网关、子网掩码和 DNS；
   - 弱信号重连时省去 DHCP 广播握手，恢复速度更快，且可避免 IP 变更导致书签或反代失效。
3. **精细调节 WiFi 发射功率（TX Power）**
   - v2 支持在 Web UI 调整 `发射功率 (8–20 dBm)`，默认 `19 dBm`；
   - 如果你在设备日志或 HA `rssi` 曲线中发现设备频繁莫名掉线或重启，往往是高发射功率瞬间拉低板载 `MT1470` 3.3V 轨所致——尝试将发射功率下调至 **`15–17 dBm`**，常可显著提升弱网链路稳定性。
4. **日常监控优先使用 Home Assistant**
   - MQTT 单次上报仅约百字节，在 `-85 dBm` 弱网下依然稳定可达；本地 Web UI 仅在配网、修改高级策略或执行 Web OTA 时按需打开即可。
5. **纯局域网 / 无外网 IoT VLAN 友好**
   - v2 已彻底移除 v1 阻塞访问 `www.baidu.com` 的设计；若部署在断外网的 IoT VLAN 中，只需在 **网络与 HA → NTP 时间同步** 填入内网路由器或 NAS 的 NTP IP，并可在 **定时与安全** 或 **网络与 HA** 页查看实时**设备时间**或点击 **`同步时间`** 立即触发校时（即便完全不校时，倒计时与条件自动关机也会立即离线工作）。

### 6.2 硬件与摆放改善建议

- **调整摆放朝向**：尽量让取电盒 ESP32-S3 所在侧（顶部靠近串口一侧）远离金属机柜壁和 Dell 电源金属壳体遮挡，或改用 2.4GHz 独立低干扰信道（1 / 6 / 11，20MHz 频宽）；
- **硬件根治（进阶改装）**：如前文 [3.6 节](#36-wifi-天线-pcb-硬件现状与-ipex-改装说明) 所述，将模组更换为同封装的 **`ESP32-S3-WROOM-1U-N16`（或 `-N8`）+ 2.4GHz IPEX 1 代外置天线** 引出外壳外侧，通常可带来 **+10 ~ +20 dB** 的信号改善。

---

## 7. v2.1 / v2.1.1 进阶特性详解

MYNOVA-SmartPower **v2.1 / v2.1.1** 在 v2.0 稳定内核基础上，针对多节点家庭 Mesh 网络、主动软保护（含 NVS 掉电锁存与重启/OTA 安全断电）、智能作业断电、风扇策略与运维可观测性进行了系统性增强，且 NVS 配置从 v1/v2.0 **自动无损迁移至 Schema v2**（原有 WiFi、MQTT、定时任务与累计电量完整保留）。

### 7.1 三层 Mesh WiFi 智能漫游与 BSSID 锁定

在多 AP / Mesh 组网环境（多个同名 SSID 节点）下，ESP32 默认往往连接首个响应的远端弱节点且不会主动切换。v2.1 提供三层协同优化（配置位于 **网络与 HA → WiFi 客户端 (STA)**）：

1. **Layer 1 — 全信道最强节点优选 + 802.11k/v**：未锁定 BSSID 时，自动启用 `WIFI_ALL_CHANNEL_SCAN`、`WIFI_CONNECT_AP_BY_SIGNAL` 以及 802.11k (`rm_enabled`) / 802.11v (`btm_enabled`)，首次连接与断线重连均优先接入同 SSID 下信号最强的节点。
2. **Layer 2 — 固件通用 RSSI 智能漫游**：当开启 **自动漫游**（`roamEnabled`，默认开启）且未锁定 BSSID 时，若当前信号持续 **30 秒** 低于触发阈值（`roamThresholdDbm`，默认 `-75 dBm`）且超过冷却时间（`roamCooldownSec`，默认 `180 秒`），固件会在后台发起定向单 SSID 扫描；仅当存在另一同 SSID 节点信号优于当前节点至少 **切换迟滞**（`roamHysteresisDb`，默认 `8 dB`）且 `> -88 dBm` 时，平滑切换至新 BSSID 并写入黑匣子事件日志。**Web OTA 传输期间会自动暂停漫游**，避免刷机中途断流。
3. **Layer 3 — 同名节点逐 BSSID 展示与一键锁定**：点击 **扫描 WiFi** 后不再合并同名节点，每行清晰显示 **`SSID · Ch{信道} · {BSSID} · {RSSI} dBm`**；点击行可填入 SSID，点击右侧 **锁定 BSSID** 可一键固定绑定该物理节点（勾选锁定 BSSID 后自动漫游与 802.11k/v BTM 会自动停用，留空并关闭锁定即可恢复自动漫游）。当前所连节点的 `BSSID` 与信道同步显示在 Web 状态栏、OLED Page 3 以及 Home Assistant 诊断实体中。

### 7.2 软件级安全保护与故障锁存（Safety Protection & Latch）

在 **定时与安全 → 软件级安全保护** 中可配置以下主动软保护项：

- **软过流 OCP (`ocpA`, `0=关`)**、**软过功 OPP (`oppW`, `0=关`)**、**软过温 OTP (`otpC`, 默认 `75°C`)**、**输入欠压 UVP (`uvpVinV`, `0=关`)**；
- **风扇停转自动断电 (`fanStallCutoff`)**：当输出功率 `≥ 50W` 且风扇停转持续 `≥ 5s` 时自动切断 12V 输出；
- **上电浪涌消隐 (`blankingSec`, `1–15s`, 默认 `4s`)**：开机瞬间仅对 OCP/OPP 屏蔽容性启动浪涌，**绝不屏蔽 OTP 过温保护**；
- **200ms 快速 3 采样复检与故障锁存 (`latchEnabled`)**：检测到越限后在 PMBus 任务内以 `200ms` 间隔连续复检确认，立即断电、记录黑匣子日志并触发 OLED / Web / HA 告警。开启锁存后，**按键、Web、HA、定时任务与来电自启均无法再次通电**，直到用户排查故障后点击 Web 仪表盘红色横幅的 **解除安全锁存**（`POST /api/safety/unlatch`）、OLED 菜单 `Unlatch Safety` 或 HA `unlatch_safety` 按钮解除锁存。

> **⚠️ 安全边界说明**：软件级保护基于 PMBus `200ms` 轮询复检，适用于防止负载过载、异常温升与散热失效；**不能替代硬件保险丝 / 断路器用于毫秒级死短路保护**。

### 7.3 智能「先工作后回落」自动断电（Arm-then-Cutoff）与会话统计

针对电池充电器、3D 打印机、电烙铁、测试台等「刚开机空载待机、接入负载工作、任务结束后功率回落」的典型场景，普通条件关机在开机空载阶段就会误触发关机。v2.1 新增 **Arm-then-Cutoff** 状态机（**定时与安全 → 先工作后回落断电**）：

- **`OFF`（未激活）** → 启用功能后进入 **`IDLE`（待机等待）**（此时即使功率很低也不会倒计时）；
- 当负载功率达到 **武装门槛 `armW`**（默认 `40 W`）后，自动进入 **`ARMED`（已武装）**；
- 工作结束后负载回落至 **回落阈值 `cutoffW`**（默认 `15 W`，须严格 `< armW`）以下，进入 **`COUNTING`（倒计时）**，持续满 **`holdMin`** 分钟（默认 `5 分钟`）后自动切断 12V 输出（若倒计时期间功率再次升至 `≥ armW`，自动复位回 `ARMED`）。
- 仪表盘同步新增 **本次会话统计卡片**，实时展示本次开机 `Wh`、`Ah`、峰值功率 `Peak W`、峰值电流 `Peak A`、最高温度 `Max T`、按 **电价单价 (`electricityPrice`)** 实时估算的本次与累计电费，以及基于电源额定功率的负载率进度条与 `Arm-then-Cutoff` 实时状态徽章。

### 7.4 额定功率自动识别与风扇保活 / 3 点温控曲线

在 **定时与安全 → 额定功率与风扇保活/曲线** 中：

- **额定功率自动识别**：上线时优先读取 PMBus `MFR_POUT_MAX (0xA7)` 与 `MFR_IOUT_MAX (0xA6)`，若个别型号未实现则自动从型号字符串（如 `750`、`1100`、`2000` 等）推断，亦支持填入手工覆盖值 `ratedPowerOverrideW`（`0 = 自动`）。
- **三种风扇模式**：
  - **`自动 (Auto)`**：完全交由 Dell 电源内部温控管理；
  - **`手动保活 (Manual Keep-Alive)`**：按设定占空比输出，并每 `keepAliveSec` 秒（默认 `4s`，`0 = 关闭`）周期重写 `FAN_COMMAND_1`，防止部分 Dell 服务器电源在数秒无指令后自动回退默认转速；
  - **`3 点温控曲线 (3-Point Curve)`**：根据最高采样温度 `max(T1, T2, T3)` 在 3 组递增节点 `(T1→P1, T2→P2, T3→P3)` 间线性插值并带 `3°C` 防抖迟滞，自动平滑调节风扇转速。

> **ℹ️ Dell 电源硬件机制**：Dell 服务器电源内部固件对风扇占空比执行 `max(内部安全下限, 设定值)`，因此**主动提前提速散热完全有效，但无法强行压低至安全下限以下或强制停转**。

### 7.5 黑匣子事件日志与配置 JSON 备份 / 恢复

在 **系统与 OTA** 标签页新增两项运维工具：

- **黑匣子事件日志（最近 32 条）**：通过 `GET /api/log` 展示最近 32 条关键事件（开机、关机、软件保护跳闸、解除锁存、PMBus 故障、Mesh 漫游、OTA、重启），包含事件类型徽章、精确触发来源（按键 / Web / HA / 定时 / 倒计时 / Arm 断电 / 软 OCP 等）、时间戳/运行时间与详情，并支持一键刷新与清空（`DELETE /api/log`）。每次发生 `SAFETY_TRIP` 或 `POWER_OFF` 时，最后一条关键记录会磨损均衡地写入 NVS，**即便设备断电重启也可追溯上次关机或跳闸原因**。
- **配置 JSON 导出 / 导入**：点击 **导出配置 JSON**（`GET /api/config/export`）可一键下载包含全部参数与定时/条件任务的 `mynova-config.json`（**自动脱敏，不包含 WiFi/AP/MQTT/Web 明文密码**）；点击 **导入配置 JSON**（`POST /api/config/import`）可在换板或批量部署时一键恢复全部配置与任务，导入 JSON 中留空的密码字段将自动保留设备当前已存密码。

---

## 8. 三槽真·不死 Boot 与免拆壳救援指南

MYNOVA-SmartPower 硬件没有板载 USB 芯片，每次拆壳接 `2.00mm` 串口都非常麻烦。**v2.2.0** 彻底引入 **三槽真·不死 Boot 架构（`factory` + `ota_0` + `ota_1`）**：由定制 2 级 Bootloader 与独立的纯 ESP-IDF 只读救援固件共同组成，即便主系统两个 OTA 槽全部刷坏、WiFi 配置异常或陷入无限重启，也无需拆壳即可通过外壳面板按键强进救援热点无线救活。

### 8.1 8MB / 16MB 精确三槽分区表（`factory` + `ota_0` + `ota_1`）

| 分区名 | Type / SubType | 8MB 起始偏移与大小 (`partitions/v2_8mb.csv`) | 16MB 起始偏移与大小 (`partitions/v2_16mb.csv`) | 职责与保护特性 |
| --- | --- | --- | --- | --- |
| `nvs` | `data / nvs` | `0x9000` / `20 KB (0x5000)` | `0x9000` / `20 KB (0x5000)` | 保存 WiFi、MQTT、定时任务、安全配置与累计电量（**进入救援模式不擦除**） |
| `otadata` | `data / ota` | `0xe000` / `8 KB (0x2000)` | `0xe000` / `8 KB (0x2000)` | 记录主系统启动槽位（`ota_0` / `ota_1`）；清空后 Bootloader 直接启动 `factory` |
| **`factory`** | **`app / factory`** | **`0x10000` / `1.25 MB (0x140000)`** | **`0x10000` / `1.25 MB (0x140000)`** | **只读不可变不死救援固件**（纯 ESP-IDF 精简内核 ~727 KB；主系统与救援 OTA 均硬禁止覆写） |
| **`app0`** | **`app / ota_0`** | **`0x150000` / `3.31 MB (0x350000)`** | **`0x150000` / `7.31 MB (0x750000)`** | 主系统固件槽位 A（首次烧录默认直启槽） |
| **`app1`** | **`app / ota_1`** | **`0x4A0000` / `3.31 MB (0x350000)`** | **`0x8A0000` / `7.31 MB (0x750000)`** | 主系统固件槽位 B（日常 Web OTA 交替升级与 15 秒回滚槽） |
| `coredump` | `data / coredump` | `0x7F0000` / `64 KB (0x10000)` | `0xFF0000` / `64 KB (0x10000)` | 崩溃现场转储 |

### 8.2 单文件一体化 `*_factory.bin` 打包机制与一次性升级说明

v2.2.0 构建产出的 `mynova_v2_esp32s3_8mb_factory.bin` / `mynova_v2_esp32s3_16mb_factory.bin` 将以下 **5 段内容**打包为**唯一一个完整镜像**：

```text
0x000000  定制 2 级 Bootloader (DIO, 支持 GPIO4 5 秒按住强进, 仅清 otadata 保留 NVS)
0x008000  三槽分区表 (partitions/v2_{8,16}mb.csv)
0x00E000  boot_app0.bin (预置 ota_seq = 1 → 首次通电直接启动 app0 主系统)
0x010000  不可变不死救援固件 (factory, 纯 ESP-IDF, ~727 KB)
0x150000  MYNOVA v2.2.0 主系统固件 (app0 / ota_0)
```

- **刷完即进主系统**：将 `*_factory.bin` 烧录到 `0x0` 并复位后，因 `0xe000` 已预置 `ota_seq = 1`，设备会**直接启动 `app0 (0x150000)` 进入正常主系统**（不会停留在救援界面），同时定制 Bootloader 与 `factory` 救援系统已永久写入 Flash；
- **⚠️ 旧版 2 分区 v2.0 / v2.1.x 升级必读**：Web OTA 仅能刷写 `ota_0`/`ota_1`，无法修改 Bootloader 与分区表。因此**从旧版 2 分区 v2.0 / v2.1.x 升级到 3 分区 v2.2.0 需要且仅需要执行 1 次有线串口烧录（`*_factory.bin` @ `0x0`）**；完成这一次有线刷机后，**此后终生不再需要拆壳接串口**！

### 8.3 进入不死救援模式的 3 种方式

无论主系统处于正常运行、配网失联还是彻底变砖状态，均有可靠路径进入 `factory` 救援模式：

1. **方式 1 — 硬件终极强进（断电免拆壳，主固件完全损坏也 100% 有效）**：
   - 拔掉 Dell 电源市电插头使主板彻底断电；
   - **按住外壳面板左键 `SET`（`GPIO4`）不放**，重新插上市电并**持续按住 5 秒**，待 OLED 显示救援界面后松开；
   - 定制 Bootloader 在加载任何主固件代码之前检测 `GPIO4` 低电平持续 5 秒，**仅擦除 `otadata`（`0xe000`）**后立即启动 `factory` 槽位——**完整保留 `nvs`（`0x9000`）中的 WiFi 账号密码、MQTT/HA 配置、定时任务与累计电量（`kWh`）**！
2. **方式 2 — 软件主动进入（无需拔电）**：
   - **Web 界面**：进入 **系统与 OTA → 设备维护 → 进入不死救援模式**（`POST /api/system/rescue`），弹窗确认后执行；
   - **OLED 面板菜单**：长按左键 `SET`（或在 Page 0 长按右键 `>`）打开设置菜单 → 选中 **`Boot Rescue`** 并二次确认；
   - 两种软件入口均会**先按顺序安全切断 12V 输出**（如果当前带载）并记录黑匣子日志，随后切换启动分区到 `factory` 并重启进入救援模式。
3. **方式 3 — 自动兜底（双 OTA 槽全毁自动回退）**：
   - 当 `app0 (ota_0)` 与 `app1 (ota_1)` 两个槽位均为空、镜像校验失败或因启动崩溃被回滚标记为无效时，Bootloader 会**自动回退启动 `factory` 不死救援固件**，杜绝永久变砖。

### 8.4 `MYNOVA-Rescue` 救援界面功能与安全保证

进入救援模式后，设备会立即点亮 OLED 显示救援状态，并拉起独立 WPA2 SoftAP 热点（纯 RAM 配置、不依赖 NVS，即便 NVS 损坏也能正常启动）：

- **热点名称（SSID）**：`MYNOVA-Rescue`
- **连接密码**：`MyNova123`（20 dBm 全功率无休眠）
- **管理地址**：`http://192.168.4.1`（内置 Captive Portal DNS 自动劫持弹窗，中英文双语内嵌网页）

在救援模式中提供以下核心能力与安全保证：

1. **12V 硬件级锁死关断（Safety First）**：救援固件在 `app_main()` 第一行即将 `GPIO6 (PS_ON_L)` 与 `GPIO7 (PS_KILL_L)` 强制配置为 `OUTPUT LOW`（带下拉并在主循环中持续复写），确保整个救援与刷机过程中 **Dell 12V 主输出绝对保持关闭**，杜绝误上电风险。
2. **弱网断点续传刷入 `ota_0` / `ota_1`**：
   - 选择对应 Flash 容量的 **`*_ota.bin`**（硬拒绝覆写 `factory` 槽，并严格校验 `0xE9`、应用魔数 `0xABCD5432`、芯片型号与 Flash 容量匹配，误选 `*_factory.bin` 会被立即拦截）；
   - 可指定刷入 `自动（优先 app0）`、`app0 (ota_0)` 或 `app1 (ota_1)`；
   - 采用 `16 KB` 分块 + 纯 JS IEEE CRC32（单块最多 8 次重试与 `409` 偏移同步，支持暂停 / 继续 / 中止 / 跨刷新续传），写入完毕后全片回读 Flash 执行 **SHA-256** 校验，通过后自动切换启动槽位并重启进入新主固件。
3. **一键切换回主系统**：页面顶部实时展示 `app0 (ota_0)` 与 `app1 (ota_1)` 的可用状态、固件版本、工程名与大小，点击任意有效槽位下方的 **从此槽位启动** 即可立即切回主系统。
4. **清空损坏 NVS（排障专用）**：若因极端异常导致 NVS 数据损坏引发主系统反复崩溃重启，可在「维护与排障」卡片点击 **清空 NVS 配置**（双重确认，提交 `CLEAR_NVS`）重置 NVS 后重启。*注意：仅在排查 NVS 损坏时使用；正常进入救援与重刷固件均不会清除 NVS。*
5. **免手机物理退出与 OLED 防烧屏**：若仅误触进入救援模式，直接在面板上**长按右键 `>` 持续 3 秒**即可自动检测并重启进入有效主固件（优先启动 `ota_0`，若 `ota_0` 无效则回退到 `ota_1`）；救援模式 OLED 同样内置 **60 秒自动变暗、5 分钟 `0xAE` 硬件息屏**防烧屏保护（按任意键或访问网页自动唤醒）。
