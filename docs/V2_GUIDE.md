# MYNOVA-SmartPower v2 升级、烧录与 Home Assistant 集成指南

本文档面向 **MYNOVA-SmartPower v2（现代化重构版）**，全面涵盖 v2 核心升级特性、**8MB / 16MB 双 Flash** 编译与烧录方法、**Flipper Zero / USB-TTL 硬件接线与安全须知**、**OLED 双按键与防烧屏息屏操作**、**Home Assistant MQTT 自动发现集成**以及**弱 WiFi 环境调优实践**。

> 适用硬件：基于 `ESP32-S3-WROOM-1-N8`（8MB Flash）或 `ESP32-S3-WROOM-1-N16`（16MB Flash）的 MYNOVA-SmartPower Dell 服务器电源智能取电盒（兼容 F495E / E495E / E750E / F750E / D750E / E1100E / L1100E / D2000E 等 PMBus 电源）。

---

## 目录

1. [v2 升级总览（v2 vs v1）](#1-v2-升级总览v2-vs-v1)
2. [8MB vs 16MB 编译与烧录指南](#2-8mb-vs-16mb-编译与烧录指南)
3. [硬件串口烧录与 Flipper Zero 实战指南](#3-硬件串口烧录与-flipper-zero-实战指南)
4. [OLED 双按键操作与防烧屏息屏指南](#4-oled-双按键操作与防烧屏息屏指南)
5. [Home Assistant 集成指南（MQTT Auto-Discovery）](#5-home-assistant-集成指南mqtt-auto-discovery)
6. [弱 WiFi 环境最佳实践](#6-弱-wifi-环境最佳实践)

---

## 1. v2 升级总览（v2 vs v1）

v2 基于 **PlatformIO + ESP32 Arduino Core 3.x（ESP-IDF 5.x）** 重构，保留全部既有硬件引脚与 Dell PMBus 协议兼容性的同时，针对 **OLED 防烧屏、弱 WiFi 可用性、Home Assistant 原生集成、免拆壳 OTA 与长期运行稳定性** 做了系统性升级：

| 维度 | v1（旧版） | v2（新版） |
| --- | --- | --- |
| **OLED 界面** | 静态硬编码页面、无节流全帧狂刷、纯白反显色块 | **Astra / WouoUI 风格非线性缓动动画**（30–60 FPS 过渡、空闲 1–2 Hz 脏刷新）、4 页仪表盘（含 60 点实时功率折线图）+ 滑动高亮菜单 |
| **息屏与防烧屏** | 默认 100% 亮度常亮，无息屏能力，24/7 待机极易烧屏 | **4 状态电源状态机**（`ACTIVE → DIM → SCREENSAVER → SLEEP`）、`0xAE` 硬件关屏停 I2C、60s 1px 像素微移（Orbiting）、夜间模式、默认 65% 亮度 |
| **Web UI 与弱网体验** | Vue + Vuetify SPA，**918 KB / 7 个请求**（LittleFS/SPIFFS），弱网加载失败或白屏 | **19.88 KB 单文件 Gzipped PROGMEM 内嵌网页**（`20,354 B`、1 个请求、缩小 **~46×**），**默认简体中文**并支持顶栏 **`中/EN`** 一键双语切换；`Cache-Control: no-cache` + `ETag`（命中返回 `304 Not Modified`）；显示实时**设备时间**并支持手动 **`同步时间`**；SSE `/api/events` 推送 + 自动降级轮询 |
| **Home Assistant** | 不支持 | **原生 ESP-IDF MQTT + HA Auto-Discovery**，LWT 离线检测、HA 重启自动重发配置、28 个开箱实体 + Energy Dashboard |
| **固件升级（OTA）** | 仅预留分区，无 OTA 代码，每次升级需拆壳接串口 | **弱网分块断点续传 Web OTA**（纯 JS CRC32 + SHA-256，明文 HTTP 局域网/AP 零 `crypto.subtle` 依赖；弱网 `< -78 dBm` 自动降为 `8 KB` 分块、每块 8 次指数退避重试与 `409` 偏移同步、支持暂停/继续/跨刷新续传、写完后全片 Flash SHA-256 校验）+ **15 秒健康运行自动回滚**（`esp_ota_mark_app_valid_cancel_rollback`） |
| **PMBus 故障与电量** | 未轮询 `STATUS_WORD`，`EIN/EOUT` 读取有 Bug 且未展示 | 完整解析 `STATUS_WORD (0x79)` 及子系统故障、支持一键 `Clear Faults`、过温（≥75°C）/ 风扇停转告警、软件积分 `kWh` + 磨损均衡 NVS 存储 + 转换效率 `Eff%` |
| **Flash 兼容性** | Arduino IDE 手动切换分区 | PlatformIO 原生支持 **`esp32s3_8mb` 与 `esp32s3_16mb`**，自动打包 `*_factory.bin` 和 `*_ota.bin`，CI 自动构建发布 |
| **核心稳定性修复** | ISR 阻塞写队列、`baidu.com` 阻塞联网检测、分片 HTTP Body 截断、`weekDays==0` 死循环、明文密码回传、NVS 孤儿键 | FreeRTOS 独立按键任务（零 ISR 队列风险）、异步 SNTP（无公网不卡顿）、分片 Body 重组、任务看门狗 `esp_task_wdt`、可选 HTTP Basic Auth、单键版本化 NVS |

---

## 2. 8MB vs 16MB 编译与烧录指南

### 2.1 确认你的 Flash 容量

MYNOVA-SmartPower 常见两个模组版本，**请务必选择与硬件匹配的固件**：

- **`ESP32-S3-WROOM-1-N8`** → 选择 **`esp32s3_8mb`**（分区表 [`partitions/v2_8mb.csv`](../partitions/v2_8mb.csv)：双 `3.75 MB` OTA 分区 `app0`/`app1` + `nvs` + `otadata` + `64 KB coredump`）
- **`ESP32-S3-WROOM-1-N16`** → 选择 **`esp32s3_16mb`**（分区表 [`partitions/v2_16mb.csv`](../partitions/v2_16mb.csv)：双 `7.5 MB` OTA 分区 `app0`/`app1` + `nvs` + `otadata` + `64 KB coredump`）

> v2 的 Web UI 直接以 Gzipped PROGMEM 编入固件镜像，**不再需要 LittleFS/SPIFFS 分区**，因此单文件即可完成全部固件与网页烧录。

不确定模组容量时，连接串口后执行以下命令读取芯片 Flash ID：

```bash
esptool.py --chip esp32s3 --port <串口> flash_id
```

在输出中查看 `Detected flash size: 8MB` 或 `16MB`。

### 2.2 本地编译命令（PlatformIO）

环境要求：Python 3.10+、PlatformIO（`pip install platformio`）。

```bash
# 1. （可选）仅当你修改了 web/ 目录下的前端代码时，重新打包 include/WebAssets.h
python3 scripts/build_web.py

# 2. 编译 8MB 版本
python3 -m platformio run -e esp32s3_8mb

# 3. 编译 16MB 版本
python3 -m platformio run -e esp32s3_16mb

# 或一次性编译两个版本
python3 -m platformio run -e esp32s3_8mb -e esp32s3_16mb
```

编译完成后，构建后脚本 [`scripts/merge_bin.py`](../scripts/merge_bin.py) 会自动在 `.pio/build/<env>/` 下生成两类镜像（也可从 GitHub Actions 的 CI 构建产物下载）：

### 2.3 `*_factory.bin` 与 `*_ota.bin` 的区别（重要！）

| 文件名 | 路径 / 来源 | 包含内容 | 使用场景 |
| --- | --- | --- | --- |
| `mynova_v2_esp32s3_8mb_factory.bin`<br>`mynova_v2_esp32s3_16mb_factory.bin` | `.pio/build/<env>/` 或 CI 构建产物 | 完整合并镜像：`bootloader (0x0000)` + `partitions (0x8000)` + `boot_app0 (0xe000)` + `firmware (0x10000)` | **首次有线串口烧录**、从 v1 升级到 v2、修改分区表或救砖时，**烧录到 `0x0` 偏移地址** |
| `mynova_v2_esp32s3_8mb_ota.bin`<br>`mynova_v2_esp32s3_16mb_ota.bin` | `.pio/build/<env>/` 或 CI 构建产物 | 仅应用程序镜像（App Partition） | **刷入 v2 之后的日常无线升级**，直接在 Web 界面 **系统与 OTA → Web OTA 固件升级** 上传 |

> **切勿混用**：
> - **不要**把 `*_ota.bin` 烧录到串口 `0x0`（缺少 Bootloader 和分区表，无法启动）。
> - **不要**把 `*_factory.bin` 上传到 Web OTA 页面（OTA 接口仅接受纯应用分区镜像）。

### 2.4 首次有线烧录命令示例

**使用 `esptool.py`（推荐，跨平台）：**

```bash
# 8MB 版本（N8）
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --before no_reset -b 115200 \
  write_flash --flash_mode qio --flash_freq 80m --flash_size 8MB \
  0x0 mynova_v2_esp32s3_8mb_factory.bin

# 16MB 版本（N16）
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --before no_reset -b 115200 \
  write_flash --flash_mode qio --flash_freq 80m --flash_size 16MB \
  0x0 mynova_v2_esp32s3_16mb_factory.bin
```

> - Windows 串口名通常为 `COMx`，Linux 为 `/dev/ttyACM0` 或 `/dev/ttyUSB0`，macOS 为 `/dev/cu.usbmodem*` 或 `/dev/cu.usbserial*`。
> - 若使用乐鑫官方 **Flash Download Tool**（Windows）：选择芯片 `ESP32-S3` → 勾选对应的 `*_factory.bin` → 偏移地址填 **`0x0`** → **不要勾选 `DoNotChgBin`** → 波特率选 `115200` 或 `460800` → 点击 `START`。

### 2.5 后续 Web OTA 弱网断点续传升级与自动回滚

刷入 v2 后，日常升级不再需要拆开外壳，即使在 `-80 dBm` 弱 WiFi 环境下也可稳定完成无线升级：

1. 浏览器访问 `http://mynova.local` 或设备局域网 IP（Web 界面默认简体中文，可在顶栏点击 **`中/EN`** 切换中英文），切换到 **系统与 OTA** 标签页；
2. 若上次升级因断网中断，页面会自动提示未完成的断点续传进度（支持点击**清除断点**重置，或重新选择同一 `.bin` 文件自动续传）；
3. 在 **Web OTA 固件升级** 区域选择对应容量的 `mynova_v2_esp32s3_<8mb|16mb>_ota.bin` 并点击 **上传升级**：
   - 浏览器内置纯 JS **CRC32 + SHA-256**（不依赖 HTTPS / `crypto.subtle`，明文 `http://` 局域网与 SoftAP 均可直接使用）；
   - 默认 `16 KB` 分块传输，当实时 WiFi `RSSI < -78 dBm` 时自动切换为 `8 KB` 小块；
   - 每块独立进行 IEEE CRC32 校验，超时或丢包自动执行最多 8 次指数退避重试（`1s → 2s → 4s → 6s`）及 `409` 偏移同步，传输期间支持 **暂停 / 继续 / 取消**；
4. 全部分块写入完成后，ESP32-S3 会回读目标 OTA 分区并执行整包 **Flash SHA-256** 校验，校验通过后自动重启进入新固件；
5. **防变砖回滚保护**：新固件启动后需健康运行满 **15 秒** 才会调用 `esp_ota_mark_app_valid_cancel_rollback()` 确认生效；若新固件因异常在 15 秒内崩溃重启，Bootloader 会自动回滚至上一个可用版本。

---

## 3. 硬件串口烧录与 Flipper Zero 实战指南

### 3.1 硬件现实与首次拆壳说明

根据仓库原理图与 PCB 文件实测：
- 主板**没有**板载 USB 口，**没有** CH340/CP2102 转串口芯片，ESP32-S3 原生 USB 引脚（`IO19`/`IO20`）未引出；
- 主板**没有** DTR/RTS 双三极管自动下载电路，`BOOT (IO0)` 与 `EN` 直接引出到 6 孔串口头；
- 由于 v1 固件未实现 OTA，**从 v1 升级到 v2 至少必须有线串口烧录 1 次**（此后即可长期使用 Web OTA）。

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
| **亮屏主页 (`ACTIVE`)** | `Right (>)` **单击** | 依次切换 4 个监控主页（平滑水平滑动动画） |
| **亮屏主页 (`ACTIVE`)** | `Right (>)` **双击** | **立即手动息屏**（快速进入 `SLEEP`；息屏状态下按任意键唤醒） |
| **亮屏主页 (`ACTIVE`)** | `Right (>)` **长按（≥1 秒）** | 非 Page 0 时快速返回 **Page 0**；已在 Page 0 时进入 **Settings 设置菜单** |
| **亮屏主页 (`ACTIVE`)** | `Left (SET)` **单击** | **两步安全开关机确认**：首次点击弹出 3 秒确认提示，3 秒内再次单击切换主 12V 电源输出 ON / OFF |
| **亮屏主页 (`ACTIVE`)** | `Left (SET)` **双击** | **立即切换**主 12V 电源输出 ON / OFF（跳过二次确认，带弹窗提示） |
| **亮屏主页 (`ACTIVE`)** | `Left (SET)` **长按（≥1 秒）** | 进入 **Settings 设置菜单** |
| **设置菜单中** | `Right (>)` **单击** | 向下移动高亮选项（平滑弹性缓动） |
| **设置菜单中** | `Right (>)` **双击** | **立即手动息屏**（快速进入 `SLEEP`） |
| **设置菜单中** | `Left (SET)` **单击** | 确认 / 切换当前选中项（电源、亮度、息屏超时、来电自启、**`WiFi STA` 开关**、AP 开关、**`Fan Speed` 风扇目标转速（0–100%，步进 10%）**、清故障、息屏、重启） |
| **设置菜单中** | `Left (SET)` 或 `Right (>)` **长按（≥1 秒）** | 退出设置菜单并返回主页 |
| **任意状态（救援恢复）** | **`Left + Right` 双键同时长按 5 秒** | **强制开启 SoftAP 救援热点**（`MYNOVA` / `MyNova123`，`10.0.10.1`），解决改错静态 IP 或 WiFi 失联问题 |

### 4.2 OLED 四大监控页面

顶部常驻 10px 紧凑状态栏（左侧 `ON`/`STB` 或倒计时 `T-xxm`，中间故障闪烁徽标或页面圆点，右侧 MQTT/HA 标识 + WiFi 信号格 / `AP` 标记）：

- **Page 0 — 主输出仪表盘**：大号 `V_out` 与 `W_out`、`I_out`、转换效率 `Eff%`、细条负载进度条（待机时切换为极简低像素 `OFF` 界面）；
- **Page 1 — 实时功率曲线**：60 点滚动 `W_out` 自动量程折线图（Sparkline）、当前 / 峰值功率与累计 `kWh`；
- **Page 2 — AC 输入与温控风扇**：`V_in`、`I_in`、`W_in`、三路温度 `T1/T2/T3`、风扇转速 RPM + 时间基准旋转图标、本次开机运行时长；
- **Page 3 — 网络与 Home Assistant 状态**：当前 STA SSID 与 IP、RSSI (dBm)、SoftAP 状态、MQTT/HA 连接状态、固件版本与 Flash 容量。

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
| `switch` | `power` | 主 12V 电源总开关 | `device_class: outlet` |
| `switch` | `ac_auto_on` | 通市电自动开启 12V 输出 | `entity_category: config` |
| `light` | `oled` | OLED 屏幕开关与亮度滑块 | 亮度范围 `0–100%`，`entity_category: config` |
| `number` | `screen_off_timeout` | 开机自动息屏时间 | `0–3600 s`（`0` = 永不息屏），`config` |
| `number` | `countdown` | 倒计时自动关机 | `0–1440 min`（`0` = 取消），`config` |
| `number` | `fan_speed` | 风扇目标转速百分比 | `0–100%`，默认禁用（Dell PSU 温控可能覆盖） |
| `sensor` | `vin` / `iin` / `win` | AC 输入电压 / 电流 / 功率 | `V` / `A` / `W` |
| `sensor` | `vout` / `iout` / `wout` | DC 12V 输出电压 / 电流 / 功率 | `V` / `A` / `W` |
| `sensor` | `eff` | 电源实时转换效率 | `%` |
| `sensor` | `kwh_in` / `kwh_out` | 累计输入 / 输出电量 | `kWh`，`energy` / `total_increasing`（支持能源面板） |
| `sensor` | `temp1` / `temp2` / `temp3` | 电源三路温度传感器 | `°C` |
| `sensor` | `fan_rpm` | 风扇实时转速 | `RPM` |
| `sensor` | `run_sec` | 本次开机持续时长 | `s` |
| `sensor` | `countdown_rem` | 倒计时剩余秒数 | `s` |
| `sensor` | `rssi` / `ip` | WiFi 信号强度 / 局域网 IP | `dBm`（`signal_strength`）/ `diagnostic` |
| `binary_sensor` | `psu_online` | PMBus 电源在线状态 | `connectivity`，`diagnostic` |
| `binary_sensor` | `psu_fault` | PMBus 故障告警状态 | `problem`，`diagnostic` |
| `button` | `clear_faults` | 清除 PMBus 锁存故障 | `diagnostic` |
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

由于 MYNOVA-SmartPower 原版 PCB 天线下方铺铜且紧贴 Dell 服务器电源金属壳体，在远离路由器或隔墙环境中往往处于 `-75 ~ -88 dBm` 的弱信号区。v2 已在底层内置 `WiFi.setSleep(false)`（关闭 Modem-Sleep 抖动）、指数退避自动重连、`19.88 KB` 单文件 Gzipped Web UI、弱网分块断点续传 Web OTA、SSE 断线自动降级轮询与原生 ESP-IDF MQTT 客户端。配合以下配置可获得最佳稳定性：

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
