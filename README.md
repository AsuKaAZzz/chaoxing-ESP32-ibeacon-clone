# 基于ESP32的学习通智慧学工异地查寝打卡

> **说人话**：用 ESP32 克隆公寓里的蓝牙信标，人不在宿舍也能扫到。

 
> 一次协议层复盘：学习通「智慧学工」晚寝查寝的判定逻辑逆向、
> 蓝牙信标广播参数提取与 ESP32 复现方法。
>
> 本文只讲**方法**。所有报文、地址、标识、时间参数均为占位符。
> **规则原理**：客户端扫到指定 iBeacon 广播、处于批次开放时段、且人脸活体通过，服务端即判定「在寝」；定位、Wi-Fi、基站均不参与判定（各个学校规则而不同以实际为准）


<table>
  <tr>
    <td align="center"><img src="docs/images/01-nrf-scan.jpg" width="200"><br/><sub>① 扫描器识别为 iBeacon</sub></td>
    <td align="center"><img src="docs/images/02-detecting.jpg" width="200"><br/><sub>② 客户端检测蓝牙信号</sub></td>
    <td align="center"><img src="docs/images/03-confirm.jpg" width="200"><br/><sub>③ 识别到设备，可确认打卡</sub></td>
    <td align="center"><img src="docs/images/04-hardware.jpg" width="200"><br/><sub>④ 硬件携带形态</sub></td>
  </tr>
</table>




## 一句话结论

该查寝流程的**唯一硬门槛是「手机能扫到指定 iBeacon 广播」**。
手机定位、Wi-Fi、基站均未观察到参与判定（各个学校规则而不同以实际为准）；人脸活体是独立且无法绕过的环节。
只要能复现出一致的广播，客户端行为与真实场景完全相同，无需改动 App。

## 全链路总图

```mermaid
flowchart LR
    A[黑盒对照实验] -->|反推| B[确认判定要素]
    B --> C[nRF Connect 抓广播]
    C --> D[参数建模<br/>ADV + SCAN_RSP 拆分]
    D --> E[ESP32 复现广播]
    E --> F[三级验证]
    F -->|不通过| C
    F -->|通过| G[方法固化]
```

## 方法总览

| 阶段 | 目的 | 工具 | 产出 |
|---|---|---|---|
| 1. 判定逻辑 | 确认服务端到底校验哪些字段 | 手机 + 对照实验 | 判定要素表 |
| 2. 参数提取 | 拿到广播原始结构与射频参数 | nRF Connect | 报文结构 + 参数表 |
| 3. 报文建模 | 拆成 ADV / SCAN_RSP 两段 | 纸笔 + 解析脚本 | 可校验的字节结构 |
| 4. 硬件复现 | 让扫描结果与真机一致 | ESP32 + Arduino | 完整固件 |
| 5. 验证 | 证明复现成功 | 串口 + 第二台手机 + 业务侧 | 三级验证记录 |

## 参数表（占位）

| 项 | 取值 | 说明 |
|---|---|---|
| 广播名 | `<设备名>` | 从抓包结果抄，注意字符与字节的差异 |
| 广播地址 | `<MAC>` | 静态随机地址，首字节高两位须为 `11` |
| iBeacon UUID | `<UUID>` | 16 字节 |
| Major / Minor | `<Major>` / `<Minor>` | 通常全网一致 |
| 报文内 TxPower | `<TxPower>` | int8，厂商标定的 1 m 参考 RSSI |
| 广播间隔 | `<间隔>` | 单位 0.625 ms，从扫描器读取 |
| 芯片发射功率 | `<功率档位>` | 与上一行是两个独立参数 |

## 报文结构（不含具体值）

```text
ADV（主动广播，≤31 字节）
  ┌ AD1: Flags
  └ AD2: 厂商自定义数据（Company ID + iBeacon 负载）
          └ 子类型 + 16 字节 UUID + Major + Minor + TxPower

SCAN_RSP（扫描响应，≤31 字节）
  ┌ AD3: Service Data（16-bit UUID + 负载，负载内含自身广播地址）
  └ AD4: 完整设备名
```

分包规则：**厂商数据进 ADV（常发），长数据与名字进 SCAN_RSP（被扫到时才回）**。
两包合计超过 31 字节，必须拆。

## 快速开始

```bash
# 1. 校验报文结构（把 <HEX> 换成你的抓包结果）
python tools/parse_adv.py "<ADV_HEX>"
python tools/parse_adv.py "<SCAN_RSP_HEX>"

# 2. 打开固件，填配置区的 5 个参数
#    firmware/beacon_clone.ino 顶部「配置区（必填）」
arduino-cli compile --fqbn esp32:esp32:esp32s3:CDCOnBoot=cdc firmware/beacon_clone.ino
arduino-cli upload  --fqbn esp32:esp32:esp32s3:CDCOnBoot=cdc -p <COM口> firmware/beacon_clone.ino

# 3. 串口验证（115200 8N1）
selftest      # 结构自检，全 PASS 才继续
info          # 参数与运行状态
raw           # 打印实际报文，与抓包逐字段对照
```

## 文档导航

| 文档 | 内容 |
|---|---|
| [00-总纲](docs/00-总纲.md) | 全链路主文档：判定逻辑 → 抓包 → 复现 → 验证 |
| [01-查寝规则结论](docs/01-查寝规则结论.md) | 判定要素与实验结论 |
| [02-信标参数与RAW解析](docs/02-信标参数与RAW解析.md) | 报文结构与长度校验 |
| [03-实现方案](docs/03-实现方案.md) | 复现步骤与编译配置 |
| [04-实测记录](docs/04-实测记录.md) | 现场图与实测结论 |
| [05-风险与边界](docs/05-风险与边界.md) | 技术边界 |
| [06-备选方案与抓包](docs/06-备选方案与抓包.md) | 虚拟位置方案与抓包路线 |
| [07-固件实现要点](docs/07-固件实现要点.md) | 12 个常见坑与正确时序 |

## 项目结构

```
.
├── README.md
├── CHANGELOG.md
├── docs/
│   ├── 00-总纲.md              全链路主文档
│   ├── 01-查寝规则结论.md       判定逻辑
│   ├── 02-信标参数与RAW解析.md  报文结构
│   ├── 03-实现方案.md           复现步骤
│   ├── 04-实测记录.md           验证记录
│   ├── 05-风险与边界.md         技术边界
│   ├── 06-备选方案与抓包.md     抓包路线
│   ├── 07-固件实现要点.md       常见坑
│   └── images/                 实测截图
├── firmware/
│   └── beacon_clone.ino        完整固件
└── tools/
    └── parse_adv.py            报文解析校验
```

## 三条铁律

1. **结构一致优先**：参数照抄抓包结果，任何"优化"（改间隔、加抖动、编造负载）都在主路径失效后才允许试验
2. **验证分三层**：串口说 OK 不算 OK，扫描器扫到才算，业务侧有记录才算
3. **先记录后动作**：每改一个参数都留下 `raw` 输出，否则排查时无法回溯

## License

MIT