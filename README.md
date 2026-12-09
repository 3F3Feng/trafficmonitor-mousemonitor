# MouseMonitor — TrafficMonitor 的鼠标电量 / DPI 插件

把无线鼠标的**电量**和当前 **DPI** 放进 [TrafficMonitor](https://github.com/zhongyang219/TrafficMonitor) 的任务栏，
样式和它自带的 CPU / 内存 / 硬盘项一致：数值后面按比例铺底色，文字直接压在色块上，没有额外的进度条控件。

![screenshot](assets/zoom.png)

- `⚡100%` — 电量，绿色背景按百分比从左向右填充，充电时数字左边多一个闪电
- `DPI 800` — 当前 DPI，整项铺底色，色相随数值从绿（低）到红（高）连续变化
- 右键 → `MouseMonitor` 子菜单 → 直接选档切换 DPI（当前档带勾）

## 数据从哪来

| 项目 | 来源 | 说明 |
| --- | --- | --- |
| 电量 | USB HID 直读 | SteelSeries 厂商页 `usage page 0xFFC0 / usage 0x01`，65 字节报文，只发只读查询（`0xD2` 无线 / `0x92` 有线） |
| DPI | SteelSeries GG REST | `/device/<id>/configurations`，读 `active_level_index` 再查 `resolution_<n>`；端口从 `coreProps.json` 现取 |
| 切 DPI | SteelSeries HID 直写 | `0x6D`（无线）/`0x2D`（有线）整表回写 + `0x51 0x00`（无线）/`0x11 0x00`（有线）存板载 flash |

除了右键菜单里主动选档，插件**不写入**任何设备设置：不改灯效、不改按键映射、不改 Windows 配置。
没有 GG 时电量照常显示，DPI 显示 `--`（但档位表读不到时菜单里也就没有可选项）。

## 切换 DPI

右键任务栏上的 `DPI` 项 → `Plugins / 插件` 子菜单里是 `MouseMonitor`，展开就是当前读到的全部档位
（比如 `400 / 800 / 1200 / 2400 / 3200`），当前档带勾，点一下即切换：

- 档位表和档位值全部来自设备本身，插件不会改你设的 CPI 数值，只改「哪一档生效」
- 切换后立刻发 `0x51 0x00` 存进鼠标板载内存，断电、换电脑都不丢
- 显示值随即更新，菜单里的勾同步移动

![右键菜单切换 DPI](assets/menu.png)

## 安装

0. 从 [Releases](https://github.com/3F3Feng/trafficmonitor-mousemonitor/releases) 下载 `MouseMonitor-x64.zip` 或 `MouseMonitor-x86.zip`。
1. 解压得到与你的 `TrafficMonitor.exe` **位宽一致**的 `MouseMonitor.dll`（x64 版 TM 用 x64 插件）。
2. 放到 `TrafficMonitor.exe` 同目录的 `plugins\` 下，例如 `D:\Documents\TrafficMonitor\plugins\MouseMonitor.dll`。
3. 把 `MouseMonitor.ini` 放到同一个目录（可选，不放就用默认值）。
4. 重启 TrafficMonitor → 右键任务栏 → 显示设置 → 勾选 `鼠标电量` / `鼠标 DPI`。

日志写在 DLL 同目录的 `MouseMonitor.log`。

## 配置

`MouseMonitor.ini`（完整注释见文件本身），常用项：

| 键 | 默认 | 作用 |
| --- | --- | --- |
| `battery_fill` | `1` | 电量项是否铺绿色底色 |
| `battery_color` | `8,152,8` | 底色，`R,G,B` 或 `#RRGGBB` |
| `dpi_fill` | `1` | DPI 项是否整项铺色 |
| `dpi_min` / `dpi_max` | `200` / `3200` | 映射到色相两端的 CPI |
| `hue_low` / `hue_high` | `140` / `0` | 两端色相（度）。140°=绿，0°=红，220°=蓝 |
| `saturation` / `brightness` | `0.90` / `0.62` | 色带饱和度 / 明度 |
| `text_color` | `255,255,255` | 文字颜色 |
| `vid` | `0x1038` | 鼠标 USB vendor id |
| `gg_port` | `0` | GG / Engine REST 端口，`0` = 从 `coreProps.json` 现取 |
| `usage_page` / `usage` | `0xFFC0` / `0x01` | 电量所在的 HID 集合（厂商自定义页） |
| `gg_device_id` | `0` | GG 设备 id；`0` = 从 `/devices` 自动探测 |
| `pid` | `0` | 只接受这个 USB PID；`0` = 接受任何会回电量包的赛睿设备 |
| `path_contains` | 空 | HID 设备路径里必须包含的子串，用来区分同型号的两只鼠标 |
| `interval_ms` | `3000` | 轮询间隔（最小 1000） |

## 兼容性

设计上不绑定具体型号：电量走「任意 SteelSeries HID 集合 + 厂商 usage page」，两种查询命令都会试，
成功的那种会被记住；DPI 走 GG 的 REST 接口，设备 id 自动探测。因此同品牌的 Aerox / Rival / Prime / Sensei
系列只要固件用同一套 HID 协议和 GG 接口就能读到。

### 插了不止一个赛睿设备

插件不会盲取"第一个匹配的 HID 集合"——那样插上赛睿键盘就可能绑错。它先把所有符合
`vid` + `usage_page`/`usage` 的集合列出来写进日志：

```
hid candidate 0: pid=1852 in=65 out=65 hid#vid_1038&pid_1852&mi_03#8&30f9bbb0&0&0000#...
hid candidate 1: pid=0x1234 in=65 out=0  hid#vid_1038&pid_1234&mi_02#...
```

然后逐个发一次电量查询，**只采纳真的回了包的那个**，键盘之类的哑候选会被跳过：

```
hid pick: pid=1852 hid#vid_1038&pid_1852&mi_03#... answered 0xD2
hid skip: pid=1234 hid#vid_1038&pid_1234&mi_02#... did not answer the battery query
```

两只鼠标都能回包时按枚举顺序取第一只，想指定就用 `pid`（不同型号）或 `path_contains`
（同型号，抄日志里的设备路径片段）。选中的路径会记住，不会每轮重新探测。

### 换传感器怎么办

内置的「DPI 编码 → CPI」表来自 TrueMove Air（Aerox 系列共用）。如果你的鼠标传感器不同，
日志里会出现 `dpi: unknown code 27`，把对应关系写进 ini 即可，不必改代码：

```ini
[dpi]
table = 4:400, 9:800, 13:1200, 27:2600, 38:3900
```

实测过：**Aerox 5 Wireless**（dongle `0x1852`，有线 `0x1854`）。
其它型号没有硬件可测，请附上 `MouseMonitor.log` 提 issue——日志里记录了设备 PID、两条命令的应答和 GG 返回的原始 JSON。

## 编译

MSVC / CMake：

```powershell
cmake -B build -A x64
cmake --build build --config Release
# 32 位 TM 用 -A Win32
```

在 Linux/macOS 上交叉编译（zig，无需 Windows）：

```sh
./build.sh          # x64
./build.sh i686     # x86
```

CI（`.github/workflows/build.yml`）在 GitHub 上同时出 x64 / x86 / mingw 三个产物。

## 提交到官方插件列表

TrafficMonitor 的插件索引是 [zhongyang219/TrafficMonitorPlugins](https://github.com/zhongyang219/TrafficMonitorPlugins)：
提 PR 在 `download/plugin_download.md`、`plugin_download_en.md` 加条目，并在 `plugins_version.xml`
里登记 `MouseMonitor.dll` 的版本号，TrafficMonitor 的「插件管理」就能检查更新。

## 许可

MIT，见 [LICENSE](LICENSE)。

---

`MouseMonitor` adds a battery item (`⚡100%`, green fill proportional to charge) and a DPI item
(hue-coded full-item fill) to TrafficMonitor's taskbar. Battery is read from the SteelSeries
HID vendor collection, DPI from the SteelSeries GG local REST API; both are read-only.
Drop the DLL matching your TrafficMonitor bitness into `plugins\`, restart, enable the items.
Settings live in `MouseMonitor.ini`. Verified on Aerox 5 Wireless; other SteelSeries models are
expected to work through the generic HID probe + GG device auto-detection.
