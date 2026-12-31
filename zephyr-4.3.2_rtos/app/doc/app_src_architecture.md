# `app/src` 应用架构设计方案

## 1. 文档目的

当前 `app/src` 已经包含 EtherCAT、CiA402、FOC、LAN9252、EoE、FoE/OTA、板级外设和 Shell 等功能，但模块边界主要按历史新增顺序形成，存在以下架构风险：

- `ecat_lan9252.c` 同时承担硬件编排、EtherCAT 周期调度、邮箱、FOC 命令转换、维护模式和 OTA 轮询。
- `ecat_drive`、`ecat_lan9252`、`ecat_ota_zephyr` 之间存在跨域直接调用，协议层可以直接影响 Flash、看门狗和功率输出。
- `struct ecat_lan9252_service` 是全局共享状态，实时环、通信线程、ADC/PWM 回调和 OTA 线程的 ownership 不够清晰。
- 板级配置以弱符号和聚合结构注入，缺少明确的硬件端口契约，功能模块难以脱离真实板卡做独立测试。
- 头文件没有形成稳定的公共 API、域内 API 和私有实现三级边界。

本文给出下一阶段的目标架构。它是重构约束和接口设计，不代表当前源码已经完全按该架构实现。现有协议和 FOC 的功能说明分别见 [EtherCAT 协议栈说明](ethercat_protocol_stack.md)、[LAN9252/FOC 调用架构](ethercat_foc_architecture.md)；OTA 的实现边界见 [OTA 实现说明](ethercat_ota_implementation.md)。

## 2. 架构目标和非目标

### 2.1 目标

1. 将硬件访问、实时控制、EtherCAT 协议、运动控制和升级服务分层。
2. 保证高优先级电流环不依赖邮箱、Flash、Shell、网络栈或动态内存。
3. 让所有跨线程数据通过明确的消息或快照接口传递，禁止共享可变结构体裸指针。
4. 让 OTA 只能申请维护锁和启动意图，不能直接调用 PWM、CiA402 或 ESC 读写。
5. 让协议栈、运动控制、OTA 核心状态机可以在主机上独立测试。
6. 保留当前 EtherCAT 固定 PDO、CiA402、DC、FoE 和 MCUboot 能力，重构优先改变边界，不改变协议语义。

### 2.2 非目标

- 本方案不新增 SoE、VoE、FSoE 或动态 PDO 映射。
- 本方案不把 LAN9252 抽象成普通网络网卡。
- 本方案不允许 OTA 远程升级 MCUboot；Bootloader 仍由独立工厂/本地流程部署。
- 本方案不在实时路径引入通用事件总线、堆分配或阻塞锁。

## 3. 目标分层

目标依赖方向如下。箭头表示“上层依赖下层提供的接口”，下层不能反向依赖上层业务。

```mermaid
flowchart TB
    APP[应用组合层\nmain / product_runtime]
    SVC[设备服务层\nOTA / diagnostics / shell]
    ECAT[EtherCAT 协议层\nAL / mailbox / PDO / EoE / FoE]
    MOTION[运动控制域\nCiA402 / drive / command bridge]
    RT[实时控制域\nADC / position / current FOC / output guard]
    PORT[平台端口层\nclock / flash / watchdog / SPI / GPIO / PWM / ADC]
    HAL[硬件适配层\nLAN9252 / board / sensor / power stage]

    APP --> SVC
    APP --> ECAT
    APP --> MOTION
    APP --> RT
    SVC --> PORT
    SVC --> MOTION
    ECAT --> MOTION
    ECAT --> PORT
    MOTION --> RT
    MOTION --> PORT
    RT --> PORT
    PORT --> HAL
```

### 3.1 平台端口层（`platform/`）

平台端口层定义稳定、可测试的硬件能力，不包含 EtherCAT 或 OTA 业务语义。

| 端口 | 职责 | 允许的实现 |
|---|---|---|
| `esc_port` | 读写 ESC 寄存器和过程 RAM | LAN9252 SPI PDI |
| `motor_sensor_port` | 取得 ADC、电流、母线、电角度和位置快照 | GD32 ADC、编码器、定时器 |
| `motor_output_port` | 关闭功率级、提交 PWM | GPIO、PWM、栅极驱动器 |
| `flash_port` | 分区擦除、写入、读取、对齐查询 | Zephyr Flash Map |
| `watchdog_port` | 安装、喂狗、请求复位 | Zephyr WDT |
| `clock_port` | 单调时间和周期时间 | Zephyr cycle/uputime |
| `board_config` | 设备身份、引脚、量程和板级回调 | 产品板级目录 |

约束：

- `platform/` 不包含 `ecat_*`、`cia402`、`ota` 头文件。
- ISR 可用的端口函数必须明确标注为 non-blocking、bounded、ISR-safe。
- Flash、Shell、网络和日志端口不得出现在电流环调用链。
- 板级代码只实现端口，不直接修改协议状态机内部字段。

### 3.2 实时控制域（`control/rt/`）

实时控制域只处理一拍控制计算和安全输出仲裁：

- `foc_adc`：原始采样转换、校准和滤波。
- `foc_position`：位置、回绕和速度估计。
- `foc_control`：Clarke/Park、PI、反变换和 SVPWM。
- `motor_current_loop`：将传感器快照和命令快照组合成一拍输出。
- `output_guard`：故障、维护锁、命令代次和参考值超时的最终仲裁。

实时控制域只接收不可变的 `motor_command_snapshot`，输出 `motor_feedback_snapshot`。它不读取 SDO、FoE、Flash 或 Kconfig 之外的业务全局变量。

建议的实时调用链：

```text
ADC/PWM 同步 ISR 或高优先级控制任务
  -> motor_sensor_port.read_snapshot()
  -> foc_adc_convert/filter
  -> foc_position_update
  -> motor_command_store.read()
  -> foc_current_controller_update()
  -> output_guard_apply()
  -> motor_output_port.commit_pwm() / disable()
  -> motor_feedback_store.publish()
```

实时路径的失败策略必须统一：任何 NaN、Inf、采样故障、母线故障、过流、命令过期或代次不一致，均撤销输出许可并调用 `motor_output_port.disable()`；不能只把三相占空比写成零后假设栅极已经关闭。

### 3.3 运动控制域（`control/motion/`）

运动控制域拥有运动语义，但不拥有 EtherCAT 邮箱或 LAN9252 硬件：

- `cia402`：CiA402 状态机、控制字、故障和状态字。
- `drive`：实际值、运动参数、错误历史和 PDO 语义。
- `command_bridge`：CSP/CSV/CST/Profile Position 等模式转换为 `motor_command_snapshot`。
- `motion_safety`：AL 状态、同步健康、维护锁和外部故障对运动许可的聚合。

运动控制域通过端口接收以下输入：

```c
struct motion_input {
    struct process_command command;       /* 来自 PDO 或本地维护命令 */
    struct motor_feedback_snapshot actual;
    struct motion_environment environment; /* AL/DC/故障/维护锁 */
};
```

输出为：

```c
struct motion_output {
    struct process_status status;
    struct motor_command_snapshot motor_command;
    uint16_t emergency_code;
    bool output_permitted;
};
```

`motion_output` 由 EtherCAT 层打包为 TxPDO，也由实时域作为命令快照读取。运动域不直接调用 PWM，不直接操作 ESC。

### 3.4 EtherCAT 协议层（`protocol/ethercat/`）

EtherCAT 层负责通信协议和过程数据，不负责具体电机算法和 Flash 事务：

- `esc`：ESC 访问接口和错误转换。
- `lan9252_transport`：LAN9252 PDI 实现；只实现 `esc_port`。
- `al`：INIT/PRE-OP/SAFE-OP/OP/BOOT 状态机。
- `pdo`：固定 RxPDO/TxPDO 字节编解码。
- `mailbox`：CoE/SDO、FoE、EoE 邮箱会话和重传。
- `od`：对象字典描述和访问分派。
- `dc`：DC 状态采集和同步健康判断。

协议层只通过以下应用端口访问业务：

| 端口 | 用途 |
|---|---|
| `motion_port` | 读写运动命令、状态、故障和维护许可 |
| `file_service_port` | FoE 文件的 open/read/write/finish |
| `diagnostic_port` | 只读诊断快照和 EMCY |
| `eoe_port` | 将完整以太网帧提交给网络适配器 |

`mailbox` 不应知道 `ecat_ota` 的具体结构；OTA 通过 `file_service_port` 注册为一个文件服务。未来添加参数文件或诊断文件时，也注册独立服务，不能继续把所有文件名判断堆到一个巨大回调中。

### 3.5 设备服务层（`services/`）

设备服务层处理非实时、可延迟和需要持久化的功能：

- `ota_manager`：OTA 会话、维护锁申请、候选镜像状态、激活和确认。
- `ota_storage`：Flash 队列、流式写入、镜像验证和持久化日志。
- `diagnostics`：状态快照、错误历史、统计和健康检查。
- `shell_service`：Shell 命令，只调用公开服务接口。

OTA 必须拆为三层：

```text
ota_protocol_adapter
  -> 将 FoE 文件/SDO 命令转换为 OTA command

ota_manager
  -> 管理 IDLE/READY/RECEIVING/VALIDATED/TEST_BOOT 等状态
  -> 申请/释放 maintenance lease
  -> 产生 flash_job，不直接擦写 Flash

ota_storage_worker
  -> 执行擦除、写入、回读、摘要、验签和 journal
  -> 只通过 ota_result 返回结果
```

当前 `ecat_ota.c` 的无操作系统状态机是一个很好的核心基础，应保留为可独立测试的 `ota_manager_core`；当前 `ecat_ota_zephyr.c` 则应拆成协议适配、平台绑定和存储 worker 三个文件。

## 4. 线程、中断和数据 ownership

### 4.1 运行上下文

| 上下文 | 主要工作 | 禁止事项 |
|---|---|---|
| 电流环 ISR/高优先级任务 | 采样、FOC、输出保护、发布反馈 | SPI、Flash、Shell、malloc、等待 mutex |
| EtherCAT 周期线程 | ESC PDI、AL、PDO、邮箱、运动域 step | Flash 擦除、长时间验签、阻塞网络调用 |
| OTA worker | Flash 擦除/写入、哈希、验签、日志 | 直接修改运动状态、直接恢复功率输出 |
| Zephyr 网络线程 | EoE/IP 协议栈 | 直接写 PWM 或 CiA402 内部状态 |
| Shell 线程 | 调试命令和只读查询 | 直接修改核心状态，绕过 command API |
| 启动线程 | 配置校验、端口绑定、线程创建 | 在 main 中立即确认 OTA 镜像 |

### 4.2 Ownership 规则

| 数据 | 唯一 owner | 其他上下文如何访问 |
|---|---|---|
| `cia402_state`、运动参数 | EtherCAT/运动线程 | 通过 motion API，禁止裸指针 |
| `motor_command_snapshot` | 运动线程发布 | RT 域读取不可变双缓冲/序列锁快照 |
| `motor_feedback_snapshot` | RT 域发布 | EtherCAT 线程读取快照 |
| `output_guard` | RT 安全域 | 维护服务只能发送 lease command |
| OTA 核心状态 | EtherCAT/服务线程 | 状态文件读取固定 snapshot |
| Flash writer/journal | OTA worker | 通过 job/result 队列 |
| ESC/PDI | EtherCAT 线程 | 其他线程不得直接调用 `lan9252_read/write` |
| 板级配置 | 启动阶段只读 | 通过 const port/config 传递 |

推荐所有跨上下文结构带有 `generation` 或 `sequence` 字段，消费者必须检查序列前后一致；不能依赖“通常只有一个线程写”这种约定。

## 5. 启动和停止流程

### 5.1 启动顺序

```mermaid
sequenceDiagram
    participant Main as product_runtime
    participant Board as board_config
    participant RT as motor_rt
    participant Ecat as ethercat_service
    participant Ota as ota_manager

    Main->>Board: load_and_validate()
    Main->>RT: init sensor/output/current loop
    Main->>Ota: init from boot status
    Main->>Ecat: bind esc/motion/mailbox/file services
    Main->>RT: enable control task, output remains revoked
    Main->>Ecat: start EtherCAT service thread
    Ecat->>Ota: publish AL/power/speed/health environment
    Ecat->>RT: publish initial command snapshot
```

启动必须是 fail-closed：任一端口、身份、Flash 分区、看门狗、信任策略或健康检查绑定失败，应用可以启动诊断输出，但不能启动 OP 运行和功率输出。

### 5.2 维护/升级停止流程

```text
主站请求维护
  -> motion_service.request_maintenance()
  -> 等待实际速度进入停止窗口
  -> output_guard.revoke()
  -> board_power.disable()
  -> AL 降到 PRE-OP/BOOTSTRAP
  -> ota_manager 接受文件服务
```

解除维护时只清除维护锁，不恢复旧的控制字、旧的命令快照或旧的 PWM 许可。必须重新经过 CiA402 使能和实时控制安全检查。

## 6. 跨层接口设计

建议在 `app/src/interfaces/` 放置只含数据类型和函数指针的端口头文件，具体实现放在对应层。端口不应包含 Zephyr 私有类型，除非该端口明确只用于 Zephyr 绑定层。

### 6.1 ESC 端口

```c
struct esc_port {
    int (*read)(void *ctx, uint16_t address, void *data, size_t length);
    int (*write)(void *ctx, uint16_t address, const void *data, size_t length);
    int (*reset)(void *ctx);
    void *ctx;
};
```

EtherCAT 协议层只依赖该接口。`lan9252.c` 是一个实现，主机测试可以使用寄存器 fake。

### 6.2 运动端口

```c
struct motion_port {
    int (*read_status)(void *ctx, struct process_status *status);
    int (*submit_command)(void *ctx, const struct process_command *command);
    int (*request_maintenance)(void *ctx, bool enable);
    int (*read_diagnostics)(void *ctx, struct motion_diagnostics *diagnostics);
    void *ctx;
};
```

`mailbox`、`pdo`、`diagnostics` 只能使用此端口，不得 include `ecat_lan9252.c` 的私有结构。

### 6.3 OTA 文件服务端口

```c
struct file_service {
    const char *name;
    int (*open)(void *ctx, bool write, uint32_t password);
    int (*read)(void *ctx, uint32_t offset, uint8_t *data,
                size_t capacity, size_t *length);
    int (*write)(void *ctx, uint32_t offset,
                 const uint8_t *data, size_t length);
    int (*finish)(void *ctx, bool commit);
    void (*acknowledged)(void *ctx);
    void *ctx;
};
```

邮箱只负责文件会话和重传；它不解释 `OTA1`、`OTC1`、`OTD1` 或镜像 TLV。协议记录的解释由 OTA adapter/manager 完成。

## 7. 目标目录结构

第一阶段可以不移动文件，只按以下目标边界增加目录和 wrapper；第二阶段再做物理迁移。

```text
app/src/
├── app/
│   ├── product_runtime.c       # 组合根、启动顺序、依赖注入
│   └── product_runtime.h
├── interfaces/
│   ├── esc_port.h
│   ├── motor_port.h
│   ├── motion_port.h
│   ├── file_service.h
│   └── platform_port.h
├── platform/
│   ├── board/                  # 板级身份、引脚和回调
│   ├── lan9252/                # SPI/PDI/ESC 适配
│   └── zephyr/                 # Flash/WDT/clock/thread 绑定
├── control/
│   ├── rt/                     # foc_adc/control/position/output_guard
│   └── motion/                 # cia402/drive/command_bridge
├── protocol/
│   └── ethercat/               # al/esc/pdo/od/mailbox/dc/eoe
├── services/
│   ├── ota/                    # manager、protocol adapter、storage worker
│   ├── diagnostics/
│   └── shell/
└── drivers/
    ├── i2c.c
    ├── uart1.c
    ├── led.c
    └── key.c
```

现有文件到目标边界的映射：

| 当前文件 | 目标归属 | 处理方式 |
|---|---|---|
| `ethercat/lan9252.c` | `platform/lan9252` | 保留纯 PDI，删除业务判断 |
| `ethercat/ecat_esc.c` | `protocol/ethercat` | 改为依赖 `esc_port` |
| `ethercat/ecat_lan9252.c` | `app` + `protocol/ethercat` | 拆成 service loop、依赖注入和线程启动器 |
| `ethercat/ecat_mailbox.c` | `protocol/ethercat` | 文件服务改为注册表，不绑定 OTA |
| `ethercat/ecat_al.c`、`ecat_dc.c` | `protocol/ethercat` | 保持纯状态/协议逻辑 |
| `ethercat/ecat_pdo.c`、`ecat_od.c` | `protocol/ethercat` | 保持纯编解码/描述，不直接访问设备全局量 |
| `ethercat/ecat_cia402.c`、`ecat_drive.c` | `control/motion` | 变成纯运动域对象 |
| `ethercat/ecat_foc_bridge.c` | `control/motion` | 输出标准 `motor_command_snapshot` |
| `foc/*.c` | `control/rt` | 保持无 Zephyr 依赖的算法库 |
| `ethercat/ecat_output_guard.c` | `control/rt` | 作为最终输出安全仲裁器 |
| `ota/ecat_ota.c` | `services/ota` | 重命名为可移植 `ota_manager_core` |
| `ota/ecat_ota_zephyr.c` | `services/ota` + `platform/zephyr` | 拆分 manager adapter 和 storage worker |
| `ota/ecat_ota_image.c` | `services/ota/image` | 纯镜像格式/策略验证 |
| `ota/ecat_ota_store.c`、`journal.c` | `services/ota/storage` | 纯存储事务，依赖 storage port |
| `ecat_board.c` | `platform/board` | 由产品板级目录提供强实现 |
| `main.c` | `app/product_runtime.c` | 只保留组合和 fail-closed 启动 |

## 8. 关键状态机边界

### 8.1 EtherCAT AL 与运动状态

AL 状态机和 CiA402 状态机必须是两个独立状态机，通过环境输入连接：

```text
AL INIT/PRE-OP/SAFE-OP/OP
    -> motion_environment.al_state

DC 同步健康、邮箱状态、外部故障、维护锁
    -> motion_environment

motion_environment + RxPDO command
    -> CiA402 / motion domain
    -> motor command snapshot + TxPDO status
```

禁止在 `ecat_al.c` 内直接操作 PWM，也禁止在 `ecat_cia402.c` 内读取 LAN9252 寄存器。

### 8.2 OTA 状态机

OTA 状态机必须拥有自己的状态，不借用 AL 或 CiA402 枚举值：

```text
IDLE
  -> MAINTENANCE_REQUESTED
  -> PREPARING
  -> READY
  -> RECEIVING
  -> VERIFYING
  -> VALIDATED
  -> ACTIVATION_REQUESTED
  -> PENDING_REBOOT
  -> TEST_BOOT
  -> CONFIRMING
  -> CONFIRMED

任何阶段 -> FAILED / ABORTED
```

状态迁移只能由 `ota_manager` 完成。Flash worker 只能返回结果；它不能把 `state` 直接改成 `VALIDATED`，不能设置维护锁，也不能调用重启。

## 9. 依赖规则和代码审查规则

### 9.1 include 规则

允许的依赖方向：

```text
app -> services/protocol/control/interfaces
services -> interfaces/platform
protocol -> interfaces/control
control -> interfaces
platform -> interfaces/Zephyr/SoC
```

禁止：

- `foc/*.c` include `zephyr/*`、`ecat_mailbox.h` 或 `ecat_ota*.h`。
- `ecat_cia402.c` include `ecat_lan9252.h`。
- `ecat_mailbox.c` include OTA 私有头并按 OTA 文件名分支。
- OTA worker include `ecat_drive.h` 并直接修改运动对象。
- Shell 直接访问任何模块的全局状态。

### 9.2 并发规则

- 每个 mutable state 必须有一个 owner。
- ISR 和线程之间只使用原子值、序列快照、环形缓冲或消息队列。
- 不允许用 `volatile` 代替同步。
- 不允许在持有自旋锁时调用 SPI、Flash、Shell、日志或网络函数。
- 任何跨线程队列都必须定义满队列、超时、取消和旧 session 结果处理策略。

### 9.3 错误规则

- 下层返回负 errno；上层决定是否转成协议错误、运动故障或 OTA 状态。
- 错误路径必须 fail-closed：输出关闭、维护锁保持、候选镜像不激活。
- 不能用 `0` 同时表示“无错误”和“尚未完成”；异步任务必须有明确状态。
- 不能通过日志文本作为状态判断依据，状态必须来自结构化快照。

## 10. 分阶段迁移计划

### 阶段 0：冻结行为和建立边界

- 固定现有协议、PDO、SDO、OTA 文件格式和错误码。
- 为 `ecat_lan9252_service`、`ecat_ota`、`ecat_mailbox` 增加 owner/线程注释。
- 增加 include 依赖检查和禁止跨层调用的静态规则。
- 保持现有 7 组主机测试全部通过。

### 阶段 1：先抽取接口，不移动算法

- 新增 `esc_port.h`、`motion_port.h`、`file_service.h`、`motor_port.h`。
- 将 `lan9252.c` 包装成 `esc_port` 实现。
- 将 `ecat_lan9252.c` 对 OTA、EoE、运动域的直接调用改为端口绑定。
- 为 `ecat_lan9252_service` 增加显式 context，逐步消除文件级业务全局变量。

### 阶段 2：拆分周期线程

- 从 `ecat_lan9252.c` 抽取 `ethercat_service_loop()`。
- 把 PDO/SDO/AL/DC/mailbox 组合保留在 EtherCAT service。
- 把 `ecat_foc_bridge_update()` 移到 motion service，只发布 command snapshot。
- 把 RT 电流环改为只消费 snapshot，不调用 EtherCAT service API。

### 阶段 3：拆分 OTA

- `ecat_ota.c` 改名/封装为 `ota_manager_core`。
- `ecat_ota_zephyr.c` 拆成 `ota_protocol_adapter.c`、`ota_platform_zephyr.c`、`ota_storage_worker.c`。
- FoE mailbox 使用文件服务注册表。
- 增加 OTA worker 的 fake flash、队列满、取消、旧 session 和复位注入测试。

### 阶段 4：完成板级组合和实机验收

- 为具体产品新增 `platform/board/<product>/board_runtime.c`，不再把产品配置放在通用 EtherCAT 文件中。
- 用静态配置完成身份、时钟、ADC、编码器、PWM、功率级和健康检查绑定。
- 验证电流环周期、SPI 访问抖动、Flash 擦写期间邮箱响应、看门狗、断电恢复和 MCUboot 回滚。
- 使用至少一个实际 EtherCAT 主站完成 PRE-OP、SAFE-OP、OP、BOOTSTRAP、FoE 和 OTA 全流程测试。

## 11. 验收标准

架构重构完成的判断标准不是“文件移动成功”，而是以下约束同时满足：

1. `foc` 和运动核心可在主机测试中编译，不链接 Zephyr。
2. 电流环调用图中没有 Flash、邮箱、Shell、网络和阻塞锁。
3. EtherCAT mailbox 可以替换 fake `file_service`，无需链接 OTA 实现。
4. OTA 核心可以在 fake Flash 和 fake Boot API 上测试，不能依赖 LAN9252 全局对象。
5. 所有跨线程状态都有 owner、传递方式和失败策略。
6. OTA、维护锁、CiA402 和输出保护之间的权限关系可通过接口检查，而不是靠调用顺序约定。
7. 默认构建仍然保持输出关闭；只有完成板级配置和启动模式核验后才开启产品 OTA profile。
8. 代码审查可以沿依赖图定位任何跨层调用，新增功能不能继续向 `ecat_lan9252.c` 堆积。

## 12. 推荐的第一批代码改动

建议下一轮只做以下小范围改动，先建立边界再做大规模移动：

1. 新增 `interfaces/` 下的四个端口头文件。
2. 给 `ecat_lan9252_service` 增加 `struct ecat_runtime_context`，将 mailbox、motion、OTA、EoE 的绑定放进 context。
3. 把 `ecat_lan9252.c` 中的 OTA 直接 include 改为 `file_service` 注册接口。
4. 把 `ecat_lan9252_foc_current_update()` 内部的命令读取改为 `motor_command_store_read()`。
5. 把板级强实现单独放到 `boards/<product>/app/src/platform/board/`，通用 `ecat_board.c` 只保留失败默认实现。
6. 增加依赖检查和两个 fake：`fake_esc_port`、`fake_motor_output_port`。

完成这六项后，代码结构会先获得清晰的 ownership 和依赖边界，后续再拆文件不会把功能行为和架构重构混在同一个变更中。
