# EtherCAT、LAN9252 通信帧格式

本文档说明本项目中三种不同的数据格式：

1. 网线上的 EtherCAT 以太网帧；
2. EtherCAT Datagram 内部的过程数据；
3. GD32 通过 SPI 访问 LAN9252 的 PDI 帧。

这三种格式不能混为一谈。GD32 不会直接收到完整的 EtherCAT 网线帧，网线帧由 LAN9252 内部的 EtherCAT Slave Controller 处理，GD32 通过 SPI 读取 LAN9252 的寄存器和过程数据内存。

## 1. EtherCAT 网线帧

EtherCAT 直接使用标准以太网帧，EtherType 为 `0x88A4`，正常周期通信不使用 TCP 或 UDP。

```text
+---------------------------+
| Destination MAC     6 B   |
| Source MAC          6 B   |
| EtherType 0x88A4    2 B   |
+---------------------------+
| EtherCAT Header      2 B  |
+---------------------------+
| EtherCAT Datagram 1      |
| EtherCAT Datagram 2      |
| ...                      |
+---------------------------+
| Ethernet Padding          |
| Ethernet FCS        4 B  |
+---------------------------+
```

EtherCAT 帧头为 2 字节：

```text
| Length 11 bit | Reserved 1 bit | Type 4 bit |
```

- `Length`：EtherCAT 数据区域长度；
- `Reserved`：保留位；
- `Type`：EtherCAT 协议类型，ESC 通常处理 `Type = 1`。

一个 EtherCAT 帧可以包含多个 Datagram，主站可以用一个帧同时访问多个从站的过程数据。

## 2. EtherCAT Datagram

每个 Datagram 的格式如下：

```text
| Cmd          1 B |
| Index        1 B |
| Address      4 B |
| Length/Flags 2 B |
| IRQ          2 B |
| Data         N B |
| WKC          2 B |
```

字段说明：

| 字段 | 说明 |
|---|---|
| `Cmd` | EtherCAT 读写命令 |
| `Index` | 主站用于匹配请求和响应的序号 |
| `Address` | 自动递增地址、配置站地址或逻辑地址 |
| `Length` | `Data` 的字节长度 |
| `Flags` | 保留位、循环标志和后续 Datagram 标志 |
| `IRQ` | 从站事件请求寄存器信息 |
| `Data` | 实际读写数据 |
| `WKC` | Working Counter，工作计数器 |

常用命令：

| Cmd | 名称 | 用途 |
|---:|---|---|
| `0x00` | NOP | 空操作 |
| `0x01` | APRD | 自动递增地址读取 |
| `0x02` | APWR | 自动递增地址写入 |
| `0x03` | APRW | 自动递增地址读写 |
| `0x04` | FPRD | 配置站地址读取 |
| `0x05` | FPWR | 配置站地址写入 |
| `0x06` | FPRW | 配置站地址读写 |
| `0x07` | BRD | 广播读取 |
| `0x08` | BWR | 广播写入 |
| `0x0A` | LRD | 逻辑地址读取 |
| `0x0B` | LWR | 逻辑地址写入 |
| `0x0C` | LRW | 逻辑地址读写，周期 PDO 常用 |
| `0x0D` | ARMW | 自动递增读、多点写 |

### WKC 工作计数器

主站根据 WKC 判断从站是否成功处理 Datagram：

- 读取成功：`WKC += 1`；
- 写入成功：`WKC += 1`；
- 读写都成功：`WKC += 3`。

如果实际 WKC 不等于主站预期值，通常表示从站未响应、地址映射错误、状态不正确或链路异常。

## 3. 本项目的 RxPDO 格式

本项目定义的 RxPDO 长度为 16 字节，主站写入从站：

| 偏移 | 长度 | 字段 | 类型 |
|---:|---:|---|---|
| `0` | 2 | Controlword | `uint16_t` |
| `2` | 1 | Mode of operation | `int8_t` |
| `3` | 1 | Reserved | - |
| `4` | 4 | Target position | `int32_t` |
| `8` | 4 | Target velocity | `int32_t` |
| `12` | 2 | Target torque | `int16_t` |
| `14` | 2 | Max torque | `uint16_t` |

项目代码位置：[`src/ethercat/ecat_pdo.c`](../src/ethercat/ecat_pdo.c)。

例如：

```text
0F 00       Controlword       = 0x000F
08          Mode              = CSP
00          Reserved
E8 03 00 00 Target position   = 1000
C8 00 00 00 Target velocity   = 200
64 00       Target torque     = 100
E8 03       Max torque        = 1000
```

本项目按小端格式解析多字节字段。

## 4. 本项目的 TxPDO 格式

TxPDO 由从站返回给主站，长度同样为 16 字节：

| 偏移 | 长度 | 字段 | 类型 |
|---:|---:|---|---|
| `0` | 2 | Statusword | `uint16_t` |
| `2` | 1 | Mode display | `int8_t` |
| `3` | 1 | Reserved | - |
| `4` | 4 | Actual position | `int32_t` |
| `8` | 4 | Actual velocity | `int32_t` |
| `12` | 2 | Actual torque | `int16_t` |
| `14` | 2 | Error code | `uint16_t` |

EtherCAT 主站实际会根据 SyncManager、FMMU 和 ESI/ENI 配置，将这些过程数据映射到 EtherCAT 逻辑地址。设备树中的：

```dts
rxpdo-address = <0x1000>;
txpdo-address = <0x1030>;
```

表示本地 LAN9252 ESC 过程数据地址示例，不一定等于网线上 Datagram 使用的逻辑地址。

## 5. GD32 到 LAN9252 的 SPI PDI 帧

### 5.1 SPI 读

```text
CS 拉低
+--------+----------+-----------+----------------+
| 0x03   | Addr High| Addr Low  | Read Data ...  |
+--------+----------+-----------+----------------+
CS 拉高
```

### 5.2 SPI 写

```text
CS 拉低
+--------+----------+-----------+----------------+
| 0x02   | Addr High| Addr Low  | Write Data ... |
+--------+----------+-----------+----------------+
CS 拉高
```

本项目的 SPI 驱动位置是 [`src/ethercat/lan9252.c`](../src/ethercat/lan9252.c)。

读取 `BYTE_TEST` 寄存器 `0x0064` 的示意：

```text
发送：03 00 64 00 00 00 00
接收：xx xx xx 21 43 65 87
结果：0x87654321
```

SPI 地址高字节优先，寄存器数据按小端顺序传输。LAN9252 普通 SPI 写操作必须完成一个完整的 32-bit 数据写入，否则写入会被判定为无效。

## 6. LAN9252 内部寄存器访问和 Process RAM 访问

LAN9252 的 SPI 外层格式始终是 `命令 + 地址 + 数据`，但内部目标地址分为两类。

### 6.1 EtherCAT CSR 寄存器

常用寄存器：

| 地址 | 寄存器 |
|---:|---|
| `0x300` | ECAT_CSR_DATA |
| `0x304` | ECAT_CSR_CMD |
| `0x130` | AL Status |
| `0x134` | AL Status Code |
| `0x220` | AL Event |

访问 EtherCAT CSR 的典型流程：

```text
1. 写访问先把数据写入 ECAT_CSR_DATA
2. 设置地址、长度、读写方向及 BUSY 启动位，写入 ECAT_CSR_CMD
3. 轮询 BUSY 位，等待操作完成
4. 读访问再读取 ECAT_CSR_DATA
```

### 6.2 EtherCAT Process RAM

过程数据 RAM 使用专用 PRAM 地址和 FIFO 寄存器：

| 地址 | 寄存器 |
|---:|---|
| `0x000 ~ 0x01C` | PRAM Read FIFO |
| `0x020 ~ 0x03C` | PRAM Write FIFO |
| `0x308` | ECAT_PRAM_RD_ADDR_LEN |
| `0x30C` | ECAT_PRAM_RD_CMD |
| `0x310` | ECAT_PRAM_WR_ADDR_LEN |
| `0x314` | ECAT_PRAM_WR_CMD |

PRAM 读流程通常是：

```text
1. 写入读取起始地址和长度
2. 启动 PRAM Read Command
3. 等待 FIFO 有数据，按 DWORD 读取，直至目标长度完成
4. 等待命令结束；不能在未排空 FIFO 时先等命令完成
```

PRAM 写流程通常是：

```text
1. 写入目标地址和长度
2. 启动 PRAM Write Command
3. 等待 FIFO 可写，按 DWORD 填入目标数据
4. 等待命令完成
```

当前驱动已实现 CSR 和 PRAM FIFO 两条访问路径。RxPDO/TxPDO 默认地址为 `0x1000/0x1030`，每个 16 字节 PDO 的三缓冲分配需要 48 字节，避免使用会重叠的旧地址 `0x1010`。SPI 时序与 PRAM 传输仍需在 LAN9252 实机验证。

## 7. 项目软件调用链

```text
EtherCAT 主站
    │ 以太网 EtherType 0x88A4
    ▼
LAN9252 EtherCAT Slave Controller
    │ 自动解析 EtherCAT Datagram
    │ FMMU / SyncManager / DPRAM
    ▼
LAN9252 本地 Process RAM
    │ SPI PDI
    ▼
GD32 ecat_lan9252_thread()
    │
    ├─ ecat_drive_exchange()
    ├─ ecat_rxpdo_unpack()
    ├─ ecat_cia402_step()
    ├─ ecat_foc_bridge_update()
    └─ 生成 FOC Id/Iq 参考值
```

GD32 不负责解析网线上的 EtherCAT Ethernet Header，也不负责 TCP/IP。LAN9252 硬件负责 EtherCAT 帧的实时处理，GD32 负责 PDO 数据解释、CiA402 状态机、FOC 控制算法和功率级驱动。

## 8. 参考资料

- [EtherCAT Technology Group：EtherCAT Technology](https://www.ethercat.org/en/technology.html)
- [Beckhoff：EtherCAT Frame and Datagram](https://infosys.beckhoff.com/content/1033/tc3_io_intro/1257993099.html)
- [Microchip：LAN9252 Data Sheet](https://www.microchip.com/content/dam/mchp/documents/OTH/ProductDocuments/DataSheets/00001909A.pdf)
