# CiA402 详细定义与本工程实现说明

## 1. 文档范围

本文面向本工程 EtherCAT 无刷电机驱动开发，说明 CiA402 的基本概念、状态机、控制字、状态字、运行模式、对象字典、PDO 映射和 FOC 对接方式。

本文为基于公开资料和当前源码整理的开发说明。正式符合性判断需要明确采用的规范版本、ETG 实施要求、设备支持能力，并执行对应测试。本文覆盖传统 32 位位置对象及常用模式，未穷举新版扩展模式、64 位位置对象及安全扩展。

CiA 是 CAN in Automation 的简称，402 是驱动器与运动控制设备规范系列编号。规范约定驱动器对外表现、控制数据和状态反馈，适用于伺服驱动器、变频器及步进驱动器等。相关内容部分进入 IEC 61800-7 系列。CiA 官方介绍还指出，新版已扩展 64 位位置值，设备的可选能力存在差异。[CiA 官方介绍](https://www.can-cia.org/can-knowledge/cia-402-series-canopen-device-profile-for-drives-and-motion-control)

## 2. 在 EtherCAT 系统中的位置

```text
PLC / 运动控制器
    │
    ├─ 生成运动轨迹和目标位置、速度、转矩
    └─ 通过 EtherCAT/CoE 发送对象数据
            │
            ▼
LAN9252 ESC → SPI PDI → MCU 从站软件
                            │
                            ├─ PDO / SDO 与对象字典
                            ├─ CiA402 状态机和模式处理
                            ├─ 位置环、速度环
                            └─ FOC 电流环 → SVPWM → 功率级
```

CoE 是 CANopen over EtherCAT，将对象字典等 CANopen 机制用于 EtherCAT。通常通过 PDO 周期交换控制字、目标值和反馈，通过 SDO 邮箱服务按需读写配置及诊断参数。PDO 的接收、发送方向以从站为基准，RxPDO 为主站发往从站，TxPDO 为从站返回主站。[CoE 与对象访问说明](https://doc.synapticon.com/node/system_integration/coe_cia_402.html)

需要同时管理两套状态。

| 状态机 | 负责的内容 | 典型状态 |
| --- | --- | --- |
| EtherCAT ESM | 从站通信及过程数据使用条件 | INIT、PRE-OP、SAFE-OP、OP |
| CiA402 PDS FSA | 驱动使能、停机、故障和恢复 | Switch on disabled、Operation enabled、Fault 等 |

进入 EtherCAT OP 后，还需要 CiA402 达到运行使能、运行模式有效、采样与功率级条件满足，才能执行电机控制。这两套状态机独立工作。[TI CiA402 从站示例](https://software-dl.ti.com/processor-industrial-sw/esd/ind_comms_sdk/am64x/09_02_00_08/docs/am64x/ethercat_slave/example2.html)

## 3. 对象字典表示方法

对象由 16 位索引和 8 位子索引定位。本文使用 `0x6040 / 子索引 0` 表示控制字，标量对象通常使用子索引 0。数组及记录对象使用其他子索引表示条目。

每个对象还需要定义数据类型、访问权限、单位、有效范围、默认值、PDO 可映射属性和适用运行模式。RO 表示只读，RW 表示可读写，权限以主站访问对象的视角描述。

对象索引、对象在 PDO 中的字节偏移、ESC 物理 RAM 地址、EtherCAT 逻辑地址分别用于不同层。主站读取逻辑地址时，由已配置的 FMMU/SyncManager 对应到过程数据区域。将索引 `0x6040` 写进一个 SPI 地址参数，不能替代对象字典访问。

## 4. 驱动状态机

### 4.1 八种基本状态

下面给出常用状态判定规则。表内“值”是掩码后的结果，完整状态字还可以包含告警、供电和模式相关位。

| 状态 | 中文含义 | 掩码 | 判定值 |
| --- | --- | --- | --- |
| Not ready to switch on | 初始化或自检尚未完成 | 0x004F | 0x0000 |
| Switch on disabled | 禁止接通 | 0x004F | 0x0040 |
| Ready to switch on | 已满足准备接通条件 | 0x006F | 0x0021 |
| Switched on | 已接通 | 0x006F | 0x0023 |
| Operation enabled | 运行使能 | 0x006F | 0x0027 |
| Quick stop active | 快速停机处理中 | 0x006F | 0x0007 |
| Fault reaction active | 正在执行故障反应 | 0x004F | 0x000F |
| Fault | 故障锁定 | 0x004F | 0x0008 |

主站应按掩码判断，例如 `(status_word & 0x006F) == 0x0027`。仅比较完整状态字是否等于 `0x0027`，会把携带其他有效标志的运行状态误判为未使能。[状态字编码参考](https://doc.synapticon.com/node/system_integration/status_and_controlword.html)

### 4.2 常用状态转换

```text
初始化和自检完成
        ↓
Switch on disabled
        │ Shutdown，常用控制字 0x0006
        ▼
Ready to switch on
        │ Switch on，常用控制字 0x0007
        ▼
Switched on
        │ Enable operation，常用控制字 0x000F
        ▼
Operation enabled
        ├─ Disable operation → Switched on
        ├─ Shutdown → Ready to switch on
        ├─ Disable voltage → Switch on disabled
        ├─ Quick stop → Quick stop active
        └─ 故障 → Fault reaction active → Fault
                                             │
                               故障解除并请求复位
                                             ▼
                                    Switch on disabled
```

这是常用路径示意。快停后的目标状态、减速方式、保持使能行为及恢复条件受所选选项码和设备能力约束。控制字请求状态转换后，主站应等待状态字确认，并设定超时。连续固定延时发送 `6 → 7 → F` 不能反映实际硬件是否已完成接通。[设备调试顺序参考](https://infosys.beckhoff.com/content/1033/ep7211/6910244747.html)

### 4.3 故障反应与复位

故障事件触发 Fault reaction active，设备按故障反应策略处理功率级和运动，然后进入 Fault。故障源解除后，故障复位使用控制字 bit7 的上升沿请求，随后检查状态字确认恢复。

完整故障处理需要记录故障原因、执行硬件关断或指定停机策略、保持故障状态，并控制复位条件。软件状态变化与功率级动作需要配合，不能仅根据枚举已变为 Fault 就认定硬件已完成关闭。

## 5. 控制字 0x6040

控制字为 16 位无符号值。基础状态转换关注 bit0、bit1、bit2、bit3 和 bit7。其他位需要根据运行模式及设备实现解释。

| 位 | 名称 | 作用 |
| --- | --- | --- |
| 0 | Switch on | 请求接通 |
| 1 | Enable voltage | 请求允许电压 |
| 2 | Quick stop | 正常命令中通常为 1，清零用于请求快停 |
| 3 | Enable operation | 请求运行使能 |
| 4–6 | 模式相关 | 例如 PP 的新设定点、立即改变、相对定位 |
| 7 | Fault reset | 故障复位请求，使用上升沿 |
| 8 | Halt | 按当前模式和设备能力暂停运动 |
| 9 | 模式相关 | 根据所选模式解释 |
| 10 | 保留 | 按采用规范及设备说明处理 |
| 11–15 | 厂商相关 | 使用设备规定的语义 |

bit2 的名称容易误解。常用使能字 `0x000F` 已将 bit2 置 1，常用快停字 `0x0002` 则将它清零。各命令在当前状态下是否被接受，需要结合状态机判断。

### 5.1 常用命令及匹配方法

以下掩码体现基础命令位。Fault reset 需要另外保存上一周期控制字，检测 bit7 上升沿。

| 命令 | 常用字值 | 主要匹配条件 |
| --- | --- | --- |
| Shutdown | 0x0006 | (CW & 0x0087) == 0x0006 |
| Switch on | 0x0007 | (CW & 0x008F) == 0x0007 |
| Enable operation | 0x000F | (CW & 0x008F) == 0x000F |
| Disable operation | 0x0007 | (CW & 0x008F) == 0x0007 |
| Disable voltage | 0x0000 | (CW & 0x0082) == 0 |
| Quick stop | 0x0002 | (CW & 0x0086) == 0x0002 |
| Fault reset | 0x0080 | 上周期 bit7=0，本周期 bit7=1 |

Switch on 与 Disable operation 的常用字值相同，作用取决于当前驱动状态。Shutdown 也是状态机命令名，它不等同于设备物理断电。以上为基础命令说明，设备的完整处理还涉及内部条件和停机选项。[控制字与状态转换参考](https://www.motion.nl/downloads/nanotec/motion-controllers/manual/C5_USB_Technical-Manual_V2.0.1.pdf)

## 6. 状态字 0x6041

状态字为 16 位无符号值，由驱动器生成并返回主站。

| 位 | 名称 | 主要含义 |
| --- | --- | --- |
| 0 | Ready to switch on | 准备接通 |
| 1 | Switched on | 已接通 |
| 2 | Operation enabled | 运行使能 |
| 3 | Fault | 存在故障 |
| 4 | Voltage enabled | 电压使能状态 |
| 5 | Quick stop | 与快停状态相关，需结合完整状态编码判断 |
| 6 | Switch on disabled | 禁止接通 |
| 7 | Warning | 告警 |
| 8 | 厂商相关 | 设备扩展状态 |
| 9 | Remote | 远程控制相关状态，支持情况依设备而定 |
| 10 | Target reached | 目标到达等模式相关反馈 |
| 11 | Internal limit active | 内部限幅生效 |
| 12–13 | 模式相关 | 设定点确认、回零完成、跟随误差等 |
| 14–15 | 厂商相关 | 设备扩展状态 |

bit10、bit12、bit13 的精确定义需要查对应模式。PP 的“设定点确认”和 Homing 的“回零完成”不能共用同一种解释。周期同步模式中的目标跟随标志也需要结合厂家文档确认。

## 7. 运行模式 0x6060 与 0x6061

`0x6060` 表示请求模式，`0x6061` 表示实际采用的模式，传统接口为 INT8。主站切换模式后应确认模式显示，再解释对应反馈位。设备仅需公开自己实际支持的能力，不能根据存在模式编号就推断设备已实现该模式。[模式选择及确认](https://doc.synapticon.com/node/sw5.4/objects_html/6xxx/6060.html)

| 数值 | 简称 | 模式 | 主要目标 |
| --- | --- | --- | --- |
| 1 | PP | 轮廓位置 | 目标位置及轨迹参数 |
| 2 | VL | 速度模式，传统模式 | 设备定义的速度控制接口 |
| 3 | PV | 轮廓速度 | 目标速度及加减速参数 |
| 4 | PT | 轮廓转矩 | 目标转矩及斜率 |
| 6 | HM | 回零 | 回零方法、速度及加速度 |
| 7 | IP | 插补位置 | 插补数据和时间参数 |
| 8 | CSP | 周期同步位置 | 每周期目标位置 |
| 9 | CSV | 周期同步速度 | 每周期目标速度 |
| 10 | CST | 周期同步转矩 | 每周期目标转矩 |

这是传统模式的常见编号集合。新版及特定设备还可能提供其他模式。负值模式需结合设备文档解释。[厂商模式实现示例](https://doc.synapticon.com/node/sw5.6/motion_control/operation_modes/switching_modes.html)

### 7.1 轮廓模式

PP 中驱动器根据目标位置、轮廓速度、加速度及减速度生成轨迹，并按模式约定处理新设定点和确认。PV 中驱动器处理速度变化的加减速过程。PT 中驱动器按转矩斜率处理变化。

因此，把 PP 目标位置直接送入位置 P 环，或把 PT 目标转矩直接换算为电流，只实现了部分目标转换，还需要补齐轮廓生成及对应的握手机制。[PT 斜率和 Halt 示例](https://doc.synapticon.com/circulo/sw5.4/motion_control/operation_modes/profiled_modes/profile_torque.html)

### 7.2 周期同步模式

```text
CSP    主站位置轨迹 → 驱动位置环 → 速度环 → 电流环
CSV    主站速度轨迹 → 驱动速度环 → 电流环
CST    主站转矩轨迹 → 转矩/电流换算 → 电流环
```

实际系统还可能增加速度、转矩前馈及偏置。周期同步控制需要明确目标更新时间、电流环周期、反馈采样时刻和超时处理，使用 DC 同步时还需要实现对应时序。单纯周期读取 PDO 不等于已经验证同步精度。[周期控制分工参考](https://infosys.beckhoff.com/content/1033/ep7211/6888432907.html)

## 8. 常用对象字典

以下为传统对象的常见类型及作用。具体访问权限、单位、可映射属性及必选性需要结合所选规范版本、设备类别和 ESI 定义。

| 索引 | 名称 | 常见类型 | 用途 |
| --- | --- | --- | --- |
| 0x1001 | Error register | UINT8 | 错误分类 |
| 0x603F | Error code | UINT16 | 驱动错误码 |
| 0x6040 | Controlword | UINT16 | 控制命令 |
| 0x6041 | Statusword | UINT16 | 状态反馈 |
| 0x605A | Quick stop option code | INT16 | 快停行为 |
| 0x605B | Shutdown option code | INT16 | Shutdown 行为 |
| 0x605C | Disable operation option code | INT16 | 禁止运行行为 |
| 0x605D | Halt option code | INT16 | Halt 行为 |
| 0x605E | Fault reaction option code | INT16 | 故障反应行为 |
| 0x6060 | Modes of operation | INT8 | 请求运行模式 |
| 0x6061 | Modes of operation display | INT8 | 实际模式显示 |
| 0x6064 | Position actual value | INT32 | 实际位置 |
| 0x6065 | Following error window | UINT32 | 跟随误差窗口 |
| 0x6066 | Following error time out | UINT16 | 跟随误差持续时间 |
| 0x606C | Velocity actual value | INT32 | 实际速度 |
| 0x6071 | Target torque | INT16 | 目标转矩 |
| 0x6072 | Max torque | UINT16 | 最大转矩 |
| 0x6077 | Torque actual value | INT16 | 实际转矩 |
| 0x607A | Target position | INT32 | 目标位置 |
| 0x607D | Software position limit | 记录，含 INT32 条目 | 软件位置上下限 |
| 0x6080 | Max motor speed | UINT32 | 最大电机速度 |
| 0x6081 | Profile velocity | UINT32 | 位置轮廓速度 |
| 0x6083 | Profile acceleration | UINT32 | 轮廓加速度 |
| 0x6084 | Profile deceleration | UINT32 | 轮廓减速度 |
| 0x6098 | Homing method | INT8 | 回零方法 |
| 0x60FF | Target velocity | INT32 | 目标速度 |
| 0x6502 | Supported drive modes | UINT32 | 支持模式位图 |

对象索引与具体条目可参照设备对象字典，厂商手册可能对特定产品作出限制或扩展。[对象目录](https://doc.synapticon.com/node/sw5.6/node/object_dict/profile_area.html)、[设备对象说明示例](https://infosys.beckhoff.com/content/1033/ep7211/1877700363.html)

### 8.1 单位换算

位置、速度必须明确“对象单位到机械弧度、弧度每秒”的比例。编码器计数、减速比、旋转方向和电机极对数需要一致处理。电角度用于 Park 变换，位置对象通常描述机械运动坐标。

传统转矩接口常按额定转矩的千分比表示。例如额定转矩 2 N·m，目标值 100 对应 0.2 N·m。将转矩换算为 Iq 还需确认电机转矩常数以及电流峰值、有效值约定。具体设备可能按额定电流给出换算定义，需要使用其对象说明。[转矩单位定义示例](https://doc.synapticon.com/node/sw5.0/objects_html/6xxx/6071.html)、[设备电流换算示例](https://infosys.beckhoff.com/content/1033/ep7211/6910244747.html)

本工程通过 `position_unit_to_rad`、`velocity_unit_to_rad_s`、`torque_unit_to_iq_a` 配置这些换算系数。系数应来自实际电机和主站对象约定。

## 9. PDO、SDO 与映射

SDO 使用对象索引访问单项数据。PDO 把已选对象按配置顺序组成过程数据，周期运行时依靠映射解释字节，通常不会在每周期数据中重复对象索引。

常见映射对象如下。

| 范围或索引 | 功能 |
| --- | --- |
| 0x1600 起 | RxPDO 映射参数 |
| 0x1A00 起 | TxPDO 映射参数 |
| 0x1C12 | 接收方向的 SyncManager PDO 分配 |
| 0x1C13 | 发送方向的 SyncManager PDO 分配 |

映射条目常用 32 位格式，依次编码对象索引、子索引、位宽。例如 `0x60400010` 表示控制字、子索引 0、16 位。具体映射对象数量和可修改条件依设备而定。[PDO 映射参考](https://doc.synapticon.com/node/sw5.4/object_dict/pdo/configuring_custom_pdo_mappings.html)

### 9.1 本工程固定 RxPDO

| 字节偏移 | 大小 | 字段 | 对应对象 |
| --- | --- | --- | --- |
| 0 | 2 | control_word | 0x6040 |
| 2 | 1 | mode_of_operation | 0x6060 |
| 3 | 1 | 预留 | 需在主站布局中明确 |
| 4 | 4 | target_position | 0x607A |
| 8 | 4 | target_velocity | 0x60FF |
| 12 | 2 | target_torque | 0x6071 |
| 14 | 2 | max_torque | 对应 0x6072 语义 |

### 9.2 本工程固定 TxPDO

| 字节偏移 | 大小 | 字段 | 对应对象 |
| --- | --- | --- | --- |
| 0 | 2 | status_word | 0x6041 |
| 2 | 1 | mode_display | 0x6061 |
| 3 | 1 | 预留，打包时为 0 | 需在主站布局中明确 |
| 4 | 4 | actual_position | 0x6064 |
| 8 | 4 | actual_velocity | 0x606C |
| 12 | 2 | actual_torque | 0x6077 |
| 14 | 2 | error_code | 0x603F |

以上各为 16 字节，是本工程选用的固定布局。PDO 在网络中按小端字节序序列化，使用 `ecat_rxpdo_unpack()` 和 `ecat_txpdo_pack()` 明确处理偏移。C 结构体的内存布局不能直接当作线缆上的字节定义。

## 10. 工程函数调用链

```text
ecat_lan9252_thread()
    │
    ├─ 取得 actuals、external_fault 快照
    ├─ 检查 LAN9252 AL 状态
    ├─ ecat_drive_exchange()
    │    ├─ ecat_esc_read() → lan9252_read()
    │    ├─ ecat_rxpdo_unpack()
    │    ├─ ecat_drive_step()
    │    │    └─ ecat_cia402_step()
    │    ├─ ecat_txpdo_pack()
    │    └─ ecat_esc_write() → lan9252_write()
    │
    └─ 交换成功且 foc_ready 时
         └─ ecat_lan9252_process_foc_command()
              └─ ecat_foc_bridge_update()
                   └─ 发布 struct ecat_motor_command 快照

ADC/PWM 实时环需要接入的路径
    ├─ 采样转换和位置读取
    ├─ ecat_lan9252_set_actuals()
    ├─ ecat_lan9252_foc_current_update()
    │    ├─ ecat_lan9252_get_foc_command()
    │    └─ foc_current_controller_update()
    └─ 将 duty.a/b/c 更新到实际 PWM，并处理错误关闭
```

`ecat_cia402_step()` 每次调用处理当前状态与控制命令，更新 `cia402->state`，再输出状态字、错误码和运行许可。FOC 桥接层检查同一个驱动状态是否为 Operation enabled，然后才计算控制参考值。

## 11. 当前工程能力与缺口

本节依据文档编写时的源码，避免把函数名称或模式编号当作完整功能已实现。

| 项目 | 当前行为 | 仍需落实的内容 |
| --- | --- | --- |
| CiA402 基本状态 | 有 8 种枚举和基础转换 | 全部所需转换及相应动作验证 |
| 初始化 | 直接进入 Switch on disabled | 自检结果与状态关联 |
| 控制字掩码 | 若干路径使用 0x0087 | Switch on 的 bit3 行为需对照规范确认 |
| Shutdown | 已支持运行态 0x0006 回退 | 实际动作与主站联调 |
| 故障复位 | bit7 上升沿并检查外部故障解除 | 各硬件故障源上板验证 |
| 故障反应 | 输出仲裁器撤销许可，状态进入 Fault | 栅极硬件保护与关断确认 |
| 错误原因 | 具体错误码、EMCY 和故障历史 | 实际故障源分类接入 |
| 状态字 | 基础状态、输出许可反馈及模式/限幅位 | 更多产品特定诊断 |
| 模式显示 | 支持能力检查，拒绝非法模式 | 实机切换时序验证 |
| PP/PV/PT | 已有轨迹、斜率、PP 握手和目标排队 | 运动参数和机械负载验证 |
| HM/IP | 桥接层未实现 | 对应的算法、对象和反馈 |
| 最大转矩 | 6072 对象及所有模式限幅，0 为零转矩 | 单位换算及电流校验 |
| SDO | 邮箱、分段、SDO Info、Abort 和 Repeat | 不声明 Complete Access/动态映射 |
| PDO | 固定 16 字节解包与打包 | ESI、SII、SM、FMMU 和映射一致性验证 |
| FOC 执行 | 有电流环计算接口 | ADC/PWM 真实调用者和栅极驱动接入 |
| LAN9252 过程 RAM | CSR/PRAM FIFO 分离 | 硬件时序及主站互操作验证 |
| 同步与通信失效 | 实际边沿/序号、漏周期统计、参考超时和 AL 看门狗 | 实机同步精度验证 |

`power_stage_enabled` 在运行和快速停机态表达软件许可；输出仲裁器在提交 PWM 后才调用实际使能回调。物理母线和功率器件状态仍需硬件采样确认。

对象字典已扩展身份、错误历史、支持模式、运动参数和同步诊断。完整入口与限制见 [功能完善与板级接入](ethercat_completion.md)。

`main()` 现在先调用板级配置钩子，再通过统一初始化入口启动服务。未提供实际板级配置时保持输出关闭；ADC/PWM 中断接线和最终闭环仍需实际硬件完成。

## 12. 调试与验证场景

1. 先用软件 ESC 或已确认的过程 RAM 读写验证 PDO 字节布局，再检查主站和从站的映射一致性。
2. 检查模式请求与模式显示，准备实际位置、速度和转矩单位换算。
3. 从 Switch on disabled 开始，发送 0x0006、0x0007、0x000F，并逐步等待状态确认。
4. 验证 0x0007、0x0006、0x0000 和 0x0002 在相关状态下的转换及实际输出动作。
5. 注入采样或栅极故障，确认故障原因、反应、锁定、功率级关闭和主站诊断反馈。
6. 在故障源持续存在和解除后分别测试复位，检查 bit7 上升沿。
7. 验证不支持的模式、通信离开 OP、PDO 更新超时和 ADC/PWM 更新超时。
8. 在各模式下检查目标变化、限幅、模式相关状态位和反馈符号。

上述为实现和测试安排，不代表这些场景已经通过硬件验证。

## 13. 工程源码与关联文档

- [状态机实现](../src/ethercat/ecat_cia402.c)
- [驱动对象访问及 PDO 交换](../src/ethercat/ecat_drive.c)
- [固定 PDO 打包和解包](../src/ethercat/ecat_pdo.c)
- [EtherCAT 到 FOC 目标转换](../src/ethercat/ecat_foc_bridge.c)
- [LAN9252 周期服务](../src/ethercat/ecat_lan9252.c)
- [FOC 电流环](../src/foc/foc_control.c)
- [项目报文格式](ethercat_frame_format.md)
- [EtherCAT 与 FOC 调用架构](ethercat_foc_architecture.md)

公开参考资料已在各节链接。厂商资料用于解释实现示例，特定设备的保留位、单位、可用模式和 PDO 长度限制需要按其产品范围理解。

