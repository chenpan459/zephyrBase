# CoE、FoE、EoE 与 DC 实现和接入

本轮新增输出仲裁、运动轮廓、SDO Info/EMCY、设备身份及可选网络后端，详见
[功能完善与板级接入](ethercat_completion.md)。

## 1. 文件与调用关系

| 文件 | 职责 |
|---|---|
| `ecat_mailbox.c/.h` | 邮箱头校验、SM0/SM1 传输、CoE/SDO、FoE 会话、EoE 分片收发 |
| `ecat_dc.c/.h` | 检查 ESC DC 能力，读取主站设置的 SYNC0 周期、下一同步时刻和系统时间 |
| `ecat_al.c/.h` | AL 状态迁移、配置校验、错误确认和运行期看门狗回退 |
| `ecat_lan9252.c/.h` | 周期调用邮箱处理；配置 SYNC0 GPIO 中断并等待同步事件 |
| `lan9252.c` | SPI 地址高字节优先、CSR BUSY 启动位、PRAM FIFO 和超时处理 |
| `ecat_drive.c` | 对象字典、固定 PDO 映射查询、CiA402 和 PDO 交换 |
| `tests/ethercat_protocol_test.c` | 不依赖硬件的协议与模拟 ESC 测试 |

```text
主站写 SM0 邮箱 → LAN9252 PRAM → ecat_mailbox_poll()
  → ecat_mailbox_handle()
      CoE → SDO 请求 → ecat_drive_sdo_read/write() → SDO 响应或 Abort
      FoE → 文件会话 → file_open/read/write/finish 回调 → DATA/ACK/ERR
      EoE → 有序分片重组 → ethernet_receive() → 板级网络接口
  → 缓存回复 → 等待 SM1 空闲 → 写完整 SM1 缓冲区 → 主站读取

板级网络发送 → ecat_lan9252_send_ethernet()
  → 发送队列 → EoE 分片 → SM1 → 主站

主站配置 DC → LAN9252 SYNC0 引脚 → GPIO ISR
  → ecat_lan9252_sync0_notify() → 唤醒通信线程 → PDO 交换和目标转换
```

## 2. 邮箱配置

通信线程在 PRE-OP、SAFE-OP、OP 和 BOOT 状态处理邮箱；FOC 仍仅在 OP 下允许。
邮箱地址和大小来自主站写入的 SM0、SM1 寄存器，不通过猜测固定地址配置。

- SM0 控制寄存器低四位为 `0x6`（Mailbox、主站写入），SM1 为 `0x2`（Mailbox、主站读取）。
- 单个邮箱缓冲区支持 42～256 字节，包含 6 字节邮箱头。
- 地址必须在 LAN9252 `0x1000～0x1FFF` 范围，两者不能重叠。
- RxPDO/TxPDO 必须与邮箱区域分开，并与 ESI/SII、主站配置一致。PDO 默认改为 `0x1000/0x1030`，每个 16 字节 PDO 预留三个硬件缓冲区。邮箱可用 `0x1200/0x1300`，各 128 字节。旧的 `0x1010` 会造成 PDO 缓冲区重叠，主站配置也需要更新。
- 读取/写入完整 SyncManager 缓冲区以触发硬件邮箱确认。SM1 满时保留待发送回复。
- 非零邮箱计数器、内容均一致的请求重放缓存回复，避免重复执行 SDO 下载和 FoE 写入。
- 支持 SM1 Repeat Request/Ack：重放上一条已读回复，同时保存并在重传结束后恢复下一条未读回复。写入失败时不确认 Repeat；保留恢复阶段供下一次轮询重试。

## 3. CoE 与 SDO

已实现 6 字节 Mailbox Header、2 字节 CoE Header 和 SDO 请求解析。
支持 expedited upload/download，以及数据在同一邮箱内的 normal download。
响应按小端输出索引、子索引、数据长度和状态，错误响应包含 32 位 SDO Abort Code。

例如 `0x6040:00 = 0x0006` 的请求：

```text
0A 00 00 00 00 13 00 20 2B 40 60 00 06 00 00 00
| 邮箱头 6 字节 | CoE |       SDO 请求 8 字节       |
```

正常响应：

```text
0A 00 00 00 00 13 00 30 60 40 60 00 00 00 00 00
```

支持控制字、运行模式、位置/速度/转矩目标、最大转矩、实际值和故障状态对象；
`0x1600/0x1A00` 和 `0x1C12/0x1C13` 可读出固定 PDO 映射。
映射内的 `0x00000008` 对应过程数据第 3 字节的 8 位预留区。
映射对象写入返回只读错误。已支持有长度声明的分段上传/下载：最多 256 字节，校验 Toggle 位、累计长度、末段填充和 3 秒超时；只有完整下载结束后才调用对象写入函数。
应用可注册 `ecat_mailbox_ops.sdo_read/sdo_write` 扩展字典；回调返回 `-ENOENT` 时回退到内置 CiA402 字典。
已增加内置字典的 SDO Info（对象列表、对象描述、条目描述及分片）和 EMCY/故障历史。
Complete Access、未知总长度的分段下载、动态 PDO 重映射尚未支持，不能在 ESI 中声明支持。

### AL 状态机与 SAFE-OP

`ecat_lan9252_thread()` 调用 `ecat_al_poll()` 读取 `0x0120 AL Control`，校验配置后写 `0x0134 AL Status Code` 和 `0x0130 AL Status`。
支持 INIT → PRE-OP → SAFE-OP → OP，以及从运行态向下回退。
INIT ↔ BOOT 仅在已注册 FoE 写入后端时可用，BOOT 仅处理 FoE 邮箱。

进入 PRE-OP 校验 SM0/SM1；进入 SAFE-OP 还校验 SM2/SM3 地址、长度、方向、三缓冲模式及分配范围。
SAFE-OP 读取目标并返回反馈，但强制 CiA402 关闭运行许可。
进入 OP 必须已收到一次新的 SM2 输出事件、FOC 配置就绪，并在启用 DC 时收到有效 SYNC0。
错误确认使用 AL Control Bit4，结合控制事件避免旧的确认位自动清除新故障。
非法跳转、无效配置、看门狗超时和同步丢失分别报告 AL 错误；运行期故障回退 SAFE-OP。

## 4. FoE 文件传输

支持 RRQ、WRQ、DATA、ACK、ERR；包号从 1 开始，WRQ 先回复 ACK 0。
小于邮箱最大数据块的 DATA 表示结束；整块大小的文件需要再传一个零长度 DATA。
检查包号、边界和重传；重复写包不会再次写入文件。
接收 ERR、会话复位或 3 秒超时触发 `file_finish(context, false)`。

启动服务前调用：

```c
struct ecat_mailbox_ops ops = {
    .file_open = board_file_open,
    .file_read = board_file_read,
    .file_write = board_file_write,
    .file_finish = board_file_finish,
    .ethernet_receive = board_eoe_receive,
    .context = board_context,
};
int ret = ecat_lan9252_configure_mailbox(&ops);
/* ret == 0 后配置 FOC/PWM，最后调用 ecat_lan9252_start()。 */
```

上述 `board_*` 是需要按目标存储/网络实现的板级函数，不是工程已有符号。
回调原型见 `ecat_mailbox.h`；所有回调在通信线程执行，应快速返回。
`file_open` 接收文件名、读写方向及密码，后端负责白名单和授权。
`file_write` 必须暂存数据；`file_finish(true)` 完成验证并提交，失败必须自行清理暂存区并返回错误。
协议代码不会自动写 Flash 或启动新固件；未注册文件后端时 FoE 返回文件访问错误。
当前未实现 FoE BUSY 流控，慢速 Flash 后端应先使用 RAM 暂存并在其他任务写入。

## 5. EoE 以太网隧道

接收端校验 6 位片号、4 位帧号、端口、32 字节块偏移和整帧容量。
按顺序重组最多 1536 字节的无 FCS 以太网帧；最后一片携带的可选时间戳不交给网络层。
接收完整帧后调用 `ethernet_receive(context, frame, length)`，该数据指针仅在回调期间有效。
发送端从任务调用 `ecat_lan9252_send_ethernet(frame, length)`，内部复制帧，按邮箱容量自动分片。
队列满返回 `-EBUSY`，调用方重试。不能从 ISR 调用该发送接口。

已实现 EoE Ethernet fragment 数据类型；Set IP/Get IP、时间戳请求等 EoE 控制服务尚未支持。
ARP、IP、UDP、TCP 可由新增的 `ecat_eoe_net` 可选虚拟网卡接入 Zephyr 网络栈；需启用网络配置片段、提供有效 MAC 并配置 IP，详见新接入说明。

## 6. DC 同步

`ecat_dc_read_status()` 读取：

| 寄存器 | 含义 |
|---|---|
| `0x0008` | DC 能力和 32/64 位时钟宽度 |
| `0x0910` | ESC 系统时间 |
| `0x0981` | DC 与 SYNC0 激活状态 |
| `0x0990` | 下一 SYNC0 时刻 |
| `0x09A0` | SYNC0 周期，单位 ns |

传播延迟测量、参考时钟选择、系统时间偏移及启动时间由主站配置。
从站不覆盖主站的 DC 寄存器。64 位读取使用高/低/高校验避免低位翻转读错。

设备树的 LAN9252 节点新增 `sync0-gpios`，应按实际接线填写；未猜测 GPIO 编号。
若板级已有 SYNC0 中断，可直接在 ISR 调用 `ecat_lan9252_sync0_notify()`。
ISR 仅发信号，SPI、邮箱和 PDO 操作在通信线程执行。
主站开启 SYNC0 后，通信线程按同步事件交换 PDO；长时间无事件关闭 FOC 许可。
未启用 SYNC0 时使用原来的 `cycle-us` 自由运行周期。

该机制同步的是通信线程及目标更新，线程调度和 SPI 仍有延迟。PWM/ADC 电流环需要硬件定时器触发；
亚微秒同步精度必须接板验证，不能由主机单元测试证明。

## 7. 主机测试

从工程根目录执行：

```sh
cmake -S zephyr-4.3.2_rtos/app/tests -B /tmp/seagull-ecat-protocol-tests
cmake --build /tmp/seagull-ecat-protocol-tests
ctest --test-dir /tmp/seagull-ecat-protocol-tests --output-on-failure
```

测试使用模拟 ESC RAM，覆盖邮箱满/空、SDO 读写和 Abort、重复请求、FoE 读写/重传/超时、EoE 分片收发、DC 参数。
另有 10000 组确定性随机畸形输入，验证解析边界。
可给 CMake 传入 `-DCMAKE_C_FLAGS='-fsanitize=address,undefined -g'`；受 ptrace 限制的运行环境需设置 `ASAN_OPTIONS=detect_leaks=0`。

GD32 板级编译验证使用显式 `board.overlay`，并在临时构建配置启用现有 LED/I²C 驱动：

```sh
# 在 zephyr-4.3.2_rtos 目录、已安装 Zephyr 构建依赖的环境中运行。
CCACHE_DISABLE=1 west build -d /tmp/seagull-ecat-protocol-overlay -b gd32f470vgh app -- \
  -DDTC_OVERLAY_FILE=boards/gd/gd32f470vgh/zephyr/board.overlay \
  -DCONFIG_LED=y -DCONFIG_LED_GPIO=y -DCONFIG_I2C=y
```

该验证不修改 `prj.conf`，也不启用默认禁用的 LAN9252 节点。
它验证 ARM 编译和链接，不包含 MCUboot 签名、烧录或主站实机互操作。

## 8. 互操作边界

本次增加的是协议处理及硬件接口实现，还不是完成一致性测试的完整从站产品。
邮箱 Repeat、有长度声明的分段 SDO、SDO Info、EMCY、身份对象配置及固定布局 AL 状态迁移/错误确认已经实现；动态 PDO 映射等未支持项见新接入说明。
需要与匹配的 ESI/SII、主站初始化序列一起联调；不得把“解析测试通过”理解为主站已经能自动识别并进入 OP。
FoE Flash 升级后端、EoE 网络接口、SYNC0 接线和电流环定时触发需按实际硬件接入。

参考：

- [Microchip LAN9252 数据手册](https://www.microchip.com/content/dam/mchp/documents/OTH/ProductDocuments/DataSheets/00001909A.pdf)
- [Beckhoff ESC 寄存器说明](https://download.beckhoff.com/download/Document/io/ethercat-development-products/ethercat_esc_datasheet_sec2_registers_v3.3.pdf)
