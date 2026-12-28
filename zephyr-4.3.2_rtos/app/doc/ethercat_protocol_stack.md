# EtherCAT 协议栈补全说明

本文说明 FOC 伺服从网设备中各协议的职责边界，以及本工程当前已经实现和仍需接入的部分。

更新：CoE/SDO 邮箱、FoE 读写会话、EoE 分片和 DC/SYNC0 接口已增加，详见
[协议实现与接入说明](ethercat_mailbox_dc.md)，其中列出支持范围、测试和互操作限制。

## 1. EtherCAT 不是单一的 TCP/IP 协议

EtherCAT 使用主站发送的以太网帧承载 EtherCAT Datagram。报文通常直接使用以太网 EtherType `0x88A4`，从站 ESC 在硬件中边转发边访问过程数据 RAM。LAN9252 的 ESC/PDI 负责物理层、EtherCAT 帧解析、地址匹配、FMMU、SyncManager、状态机和 WKC 处理；GD32 SoC 通过 SPI 访问 LAN9252 的寄存器和双端口 RAM。

因此，LAN9252 不是 TCP/IP 网卡，工程中也不应把 EtherCAT 周期通信实现成 UDP/TCP socket。TCP/IP 只有在启用 EoE，并且额外实现 IP/ARP/UDP/TCP 协议栈时才存在。

## 2. 协议和功能分层

| 层/协议 | 主要作用 | LAN9252/ESC 负责 | GD32 应用负责 | 当前工程 |
|---|---|---|---|---|
| EtherCAT Data Link | EtherCAT 帧、Datagram、寻址、WKC、环网转发 | 主要由 ESC 完成 | 配置 ESC、读取诊断 | 已接入 PDI 访问，周期帧由主站产生 |
| EtherCAT State Machine | INIT、PRE-OP、SAFE-OP、OP 状态转换 | AL 状态寄存器及硬件事件 | 处理主站状态请求，校验配置和运行条件 | 已实现固定布局的状态迁移、BOOT、错误确认和故障回退 |
| FMMU/SyncManager | 将逻辑地址映射到 ESC RAM，保护过程数据 | ESC 硬件 | 初始化地址和映射 | 已支持固定 RxPDO/TxPDO 地址，需与 ESI/SII 一致 |
| CoE | CANopen over EtherCAT；邮箱、SDO、PDO 映射、对象字典 | 邮箱 RAM、部分 ESC 通道 | 解析 CoE 命令并操作对象字典 | 已实现标量/分段 SDO、SDO Info、EMCY、Repeat 和固定映射查询 |
| PDO | 周期控制字、目标值、状态字、反馈值 | SyncManager 搬运数据 | 解析/打包字段，执行 CiA402/FOC | 已实现固定布局 PDO |
| CiA402 | 驱动状态机、运行模式和 0x6040/0x6041 等对象 | 不负责电机状态逻辑 | 状态机、故障、模式转换 | 已实现核心状态机并补充故障码、快停 |
| DC | Distributed Clocks，同步从站时钟和周期 | ESC 计时器、Latch/Sync0 | 使用同步中断；主站负责时钟配置 | 已读取主站配置并接入 SYNC0 唤醒，需实机验证 |
| FoE | 通过 EtherCAT 邮箱传输文件 | 邮箱通道 | 文件会话、存储后端、升级策略 | 已实现读写、重传和超时；存储由回调接入 |
| EoE | 通过 EtherCAT 隧道传输普通以太网帧 | 邮箱通道 | 重组分片，交给网络接口 | 已实现分片收发和可选 Zephyr 虚拟网卡；EoE IP 控制服务未支持 |
| SoE | Servo over EtherCAT，面向某些伺服驱动器 | 邮箱通道 | IDN 参数和驱动对象 | 本项目采用 CiA402，不需要同时实现 |
| VoE | Vendor over EtherCAT，厂商自定义邮箱协议 | 邮箱通道 | 自定义命令 | 未实现 |
| FSoE | Safety over EtherCAT，安全控制 | 传输通道 | 安全状态机和认证安全硬件 | 不能仅靠普通 FOC 软件补齐 |

## 3. 当前代码的正常调用链

```text
主站 EtherCAT 周期帧
        |
        v
LAN9252 ESC: EtherCAT 帧解析/FMMU/SyncManager/WKC
        |
        v  SPI PDI
ecat_lan9252_thread()
        |
        +-- ecat_drive_exchange_with_fault()
        |       +-- ecat_esc_read(): 读取 RxPDO
        |       +-- ecat_rxpdo_unpack(): 解析控制字和目标值
        |       +-- ecat_cia402_step_with_fault(): 决定是否允许运行
        |       +-- ecat_txpdo_pack(): 生成状态字和反馈
        |       +-- ecat_esc_write(): 写回 TxPDO
        |
        +-- ecat_foc_bridge_update(): 将 CSP/CSV/CST 转为 Id/Iq 参考值
                |
                +-- ecat_lan9252_foc_current_update()
                        +-- ADC 故障映射为 CiA402 错误码
                        +-- FOC 电流 PI + SVPWM
                        +-- PWM 回调写入实际定时器比较寄存器
```

## 4. 还需要补齐的协议代码

### 4.1 CoE 邮箱和 SDO

`ecat_mailbox_poll()` 已把 CoE 报文分派到 `ecat_drive_sdo_read()` 和 `ecat_drive_sdo_write()`，完成：

1. 读取/写入 ESC Mailbox SyncManager 的邮箱缓冲区。
2. 识别 CoE Header、SDO Command Specifier、Index、SubIndex 和数据长度。
3. 将上传/下载请求分派给对象字典。
4. 返回正常响应或 SDO Abort Code，例如对象不存在、长度错误、状态不允许。
5. 提供固定 PDO 映射对象（`0x1600`、`0x1A00`、`0x1C12`、`0x1C13`）查询。

已补充分段 SDO、SDO Info、EMCY、身份对象、Repeat 和固定布局 AL 状态迁移；固定 PDO 产品不声明动态映射。
当前集成方式与测试边界见 [功能完善与板级接入](ethercat_completion.md)。

### 4.2 DC 同步

如果 FOC 周期要求低抖动，应由主站启用 DC/Sync0，并在 ESC 配置中断或锁存事件。电流环不能只依赖普通 Zephyr 线程唤醒；实际项目应让 PWM 更新和 ADC 采样绑定同一硬件定时基准，EtherCAT 周期线程只处理过程数据和参考值。

### 4.3 EoE/FoE 的取舍

FOC 伺服通常优先实现 CoE + CiA402 + PDO + DC。FoE 可用于固件升级，但需要掉电保护、镜像校验和回滚；EoE 会占用邮箱带宽，只有需要在 EtherCAT 网络中提供调试 IP 或维护服务时才实现。SoE、VoE、FSoE 不应为了“协议完整”而盲目加入，应按主站和安全认证需求选择。

## 5. 本次代码完善点

- 故障复位改为 `0x0080` 上升沿检测，并要求外部错误码已清零。
- `0x0006` 在 OPERATION ENABLED 下回退到 READY TO SWITCH ON。
- 外部故障可以传递 `0x2310` 过流、`0x3220` 欠压和 `0x3210` 过压等错误码。
- QUICK STOP ACTIVE 保持功率级许可，速度环目标变为零，执行受控减速。
- 增加功率级回调和 PWM 占空比回调，分别连接栅极驱动使能 GPIO 和定时器比较寄存器。

## 6. 参考

- EtherCAT Technology Group: <https://www.ethercat.org/en/technology.html>
- Synapticon CiA 402 over EtherCAT: <https://doc.synapticon.com/node/system_integration/coe_cia_402.html>
- TI EtherCAT CiA402 示例: <https://software-dl.ti.com/processor-industrial-sw/esd/ind_comms_sdk/am64x/09_00_00_03/docs/api_guide_am64x/EXAMPLE_MOTOR_DRIVE.html>
