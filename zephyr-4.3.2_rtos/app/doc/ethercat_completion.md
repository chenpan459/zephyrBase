# EtherCAT 功能完善与板级接入

本文对应本轮源码更新。软件回归通过不等同于实际电机闭环、主站互操作或 ETG 一致性测试通过。

MCU 应用固件的 FoE 下载、Flash 存储、MCUboot 试运行及回滚规划见 [升级设计方案](ethercat_firmware_update.md)，已开发的软件模块、构建和主站操作见 [OTA 模块实现与使用](ethercat_ota_implementation.md)。

## 1. 修复与新增功能

| 项目 | 当前处理 |
|---|---|
| 栅极重新使能竞态 | `ecat_output_guard` 在同一 IRQ/SMP 临界区内校验故障、命令代次、参考值有效期，提交 PWM 后才使能栅极 |
| 命令计算期间发生故障 | 旧代次 PWM 被拒绝；清除故障不会恢复旧许可 |
| 参考值更新超时 | 超过 3 个配置周期，电流环自身撤销许可并锁定 `0xFF04`，无需等待邮箱线程恢复 |
| 电流环停止更新 | 成功提交间隔超过 5 个电流环周期，由服务线程或下一次电流环检查撤销输出，报告 `0xFF06` |
| FoE 提交/写入失败重传 | 缓存 ERR 响应；同一个 DATA 使用新邮箱计数器重发时仍收到原 ERR，不再返回旧 ACK |
| 运行模式 | 拒绝未支持的 SDO 模式写入；非法 PDO 模式不回显为实际模式，并在运行请求时进入故障 |
| Profile Position | 新目标边沿、确认位、绝对/相对目标、立即切换、单个目标排队、加减速、Halt、到位窗口及时间 |
| Profile Velocity/Torque | 按配置加减速度/转矩斜率更新参考值 |
| 快停 | 按 `0x6085` 减速，实测速度进入停机窗口后再完成；`0x605A=2` 停止后禁用，`=6` 保持快停态并允许重新使能 |
| 跟随误差 | `0x6065/0x6066` 窗口和持续时间；超限撤销命令并锁定故障 |
| DC | SYNC0 实际边沿时间、序号、漏周期、积压和最大抖动；信号量仅用于唤醒 |
| 自由运行 | 绝对调度点，超期后不突发追赶；速度环使用实际参考值更新间隔 |
| CoE | SDO Info 对象列表/对象描述/条目描述及分片；EMCY 队列和 8 条错误历史 |
| 板级初始化 | `main()` 获取完整板级配置后再初始化，不再先启动服务后提示用户配置 |
| FoE 后端 | 新增单文件白名单、带提交/回滚的 RAM 文件存储，可通过 FoE 上传/下载 |
| EoE 后端 | 可选 Zephyr 虚拟网卡，支持把帧交给 Zephyr ARP/IPv4/TCP/UDP 栈 |

`0x6072=0` 现在表示零转矩限制，取消了旧实现中“0 表示无限制”的约定。
所有模式的 Iq 均受 `0x6072` 和板级最大电流限制。主站必须正确下发该 PDO 字段。

## 2. 主要源码

- `ecat_output_guard.c/.h`：唯一的 PWM/栅极使能仲裁入口。
- `ecat_sync.c/.h`：同步边沿和调度诊断，不依赖 Zephyr，可主机测试。
- `ecat_foc_bridge.c/.h`：Profile 轨迹、快停和 FOC 参考值。
- `ecat_drive.c/.h`：模式接收、状态反馈、对象字典和故障记录。
- `ecat_od.c/.h`：内置对象元数据，用于 SDO Info。
- `ecat_foe_store.c/.h`：RAM 文件后端。
- `ecat_eoe_net.c/.h`：可选 Zephyr Ethernet 接口。
- `ecat_entropy_gd32.c`：网络版所需的 GD32F470 硬件 TRNG 适配；时钟/种子错误直接返回失败，无伪随机回退。
- `ecat_board.c`：板级配置弱接口，未提供配置时返回 `-ENOSYS`。

## 3. 板级启动流程

```text
main()
  → ecat_board_get_configuration()
       板级先配置关闭的栅极、PWM、ADC、编码器及硬件保护
       返回身份、电机单位/限值、硬件回调和可选邮箱后端
  → ecat_lan9252_initialize()
       校验 → 配置身份/FOC/PDO/邮箱 → 注册输出回调 → 启动服务
  → 板级 PWM/ADC 中断周期调用 ecat_lan9252_foc_current_update()
```

需要在编译的板级 C 文件中提供 `ecat_board_get_configuration()` 强实现，填写
`struct ecat_lan9252_config`。默认弱实现不会猜测接线、Vendor ID、电机极对数、单位比例或 PI 参数。
缺少配置时 `main()` 明确打印原因，保持输出关闭，Shell 仍可用于诊断。

配置至少包含：

- 实际 `vendor_id/product_code/revision/serial_number`，并与 ESI/SII 一致。
- `foc` 原有单位转换、速度 PI、最大速度和最大 Iq。
- 新增 `profile_acceleration_rad_s2`、`quick_stop_deceleration_rad_s2`、`torque_slope_a_s`、`stopped_speed_rad_s`，均需正数。
- `power` 和 `pwm` 回调及其上下文。
- PDO 默认地址 `0x1000/0x1030`，各为 16 字节数据并保留三个硬件缓冲区。
- 邮箱后端可选；DC 需要实际 SYNC0 接线或板级 ISR 调用 `ecat_lan9252_sync0_notify()`。

PWM/栅极回调运行在自旋锁临界区，必须短小、非阻塞、可从 ISR 调用，禁止等待互斥锁、SPI、文件操作或重入 EtherCAT API。
使用已配置的寄存器或已确认无锁的 ISR 安全驱动入口；避免引入其他驱动锁的反向获取。
电流环接口应由可调用 Zephyr 内核 API 的普通 ISR/任务执行，不在 zero-latency ISR 中调用。
`power(false)` 必须立即关闭实际栅极输出；硬件过流保护仍应接定时器 Break/栅极驱动器故障输入。

板级电流环还必须按正确的硬件时序完成 ADC 校准、编码器角度换算，并调用
`ecat_lan9252_set_actuals()` 回传位置、速度和转矩。

## 4. 重要对象

| 对象 | 作用 |
|---|---|
| `0x1000` | CiA402 规范编号，当前不指定额外设备类别位 |
| `0x1001/0x1003` | 错误寄存器/错误历史；向 `1003:0` 写 0 清除历史 |
| `0x1008/0x1009/0x100A` | 软件提供的设备名和开发版本占位字符串 |
| `0x1018` | 板级身份，Vendor ID/Product Code 为 0 时不允许进入 OP |
| `0x6502` | 支持模式：1、3、4、8、9、10 |
| `0x605A` | 支持快停策略 2、6；运行和快停期间禁止修改 |
| `0x6065/0x6066` | 跟随误差窗口/时间；窗口 `0xFFFFFFFF` 为禁用 |
| `0x6067/0x6068` | PP 到位窗口/时间 |
| `0x6081/0x6083/0x6084` | Profile 速度、加速度、减速度 |
| `0x6085/0x6087` | 快停减速度/转矩斜率 |
| `0x1C00` | SM0～SM3 通信类型 |
| `0x1C32/0x1C33` | 同步类型、周期、支持能力、漏周期计数和同步错误 |
| `0x2001:1..5` | 厂商诊断：漏周期、积压/调度超期、最大抖动 ns、EMCY 丢弃数、EoE 丢帧数 |

`1C32/1C33:1` 仅 INIT/PRE-OP 可写 0（自由运行）或 2（DC SYNC0）；进入 SAFE-OP 时与 ESC 配置不符则报 AL `0x0030`。
进入 OP 等待首个输出、应用就绪或 SYNC0 超过 5 秒，分别返回 AL `0x0018/0x0019/0x0034`。

新增厂商故障码：

| 错误码 | 含义 |
|---|---|
| `0xFF01` | 电流环计算或 PWM 数值无效 |
| `0xFF02` | PWM 硬件回调失败 |
| `0xFF03` | 不支持的运行模式 |
| `0xFF04` | 参考值超时 |
| `0xFF05` | 跟随误差超限 |
| `0xFF06` | 电流环/PWM 提交超时 |

这些是本工程定义，不冒充通用 CiA402 标准错误码。硬件故障解除后需显式清除外部故障输入，再完成 CiA402 Bit7 上升沿复位；AL 错误需另外确认。

## 5. FoE RAM 后端

板级分配两个不重叠、容量相同的数组和一个长期存活的 `struct ecat_foe_store`，调用：

```c
ecat_foe_store_init(&store, "parameters.bin", committed, staging,
                   capacity, initial_length, password);
```

将 `ecat_foe_store_open/read/write/finish` 分别注册到 `config.mailbox.file_*`，
`config.mailbox.context = &store`。文件名必须精确匹配；初始内容由板级放入 committed。
中途超时/ERR/失败不会修改原内容，成功结束才提交 staging。

这是 RAM 文件传输后端，复位后不保留数据。Flash 固件升级仍需板级实现暂存区、镜像验证、提交和回滚，不能把 RAM 文件传输当成升级完成。

## 6. 可选 EoE 网络构建

```sh
# 在 zephyr-4.3.2_rtos 目录运行，使用正确的 Zephyr Python/SDK 环境。
west build -d /tmp/seagull-ecat-eoe-board -b gd32f470vgh app -- \
  -DDTC_OVERLAY_FILE=boards/gd/gd32f470vgh/zephyr/board.overlay \
  -DEXTRA_DTC_OVERLAY_FILE=ethercat_eoe.overlay \
  -DEXTRA_CONF_FILE=ethercat_eoe.conf \
  -DCONFIG_LED=y -DCONFIG_LED_GPIO=y -DCONFIG_I2C=y
```

板级配置设置 `use_zephyr_eoe = true`，提供实际唯一的单播 `eoe_mac`。
初始化自动接入 EoE RX 回调，保留邮箱 context 给 FoE/其他应用回调使用。
虚拟接口为 `ecat_eoe`，通过 Zephyr 网络配置 API 或 `net` Shell 配置本机 IP；主站配置对应 EoE 端口和路由。
未配置有效 MAC、未启动服务或没有正常邮箱通信时接口不置在线。
GD32 网络构建使用片上 TRNG，实际芯片时钟和熵源工作情况仍需上板验证。

EoE Set IP/Get IP、MAC 过滤和时间戳请求控制服务尚未实现，所以本机 IP 通过 Zephyr 配置。
网络缓冲区耗尽按丢帧统计，不再向主站伪造邮箱长度错误。

## 7. 生成 ESI 初稿

`tools/generate_esi.py` 要求显式传入真实 Vendor ID、Product Code 和 Revision，
生成 `SeagullFOC.xml` 与共用身份宏头文件，避免两处人工填写不同的身份值。
命令格式：

```text
python3 app/tools/generate_esi.py --vendor-id <实际整数或0x十六进制> \
  --product-code <实际值> --revision <实际值> --output <新输出目录> [--dc] [--foe] [--eoe]
```

可选标志仅在接线/后端确已提供时启用。默认固定 PDO、禁止动态映射和 Complete Access；不覆盖已有生成文件。
生成器只提供 ESI 初稿，需用 ETG ESI Schema 和主站配置工具验证。
它不生成 LAN9252 SII EEPROM 镜像，因为 PDI 模式、同步引脚、时钟和 EEPROM 配置必须使用实际板级数据。

## 8. 验证与边界

```sh
cmake -S zephyr-4.3.2_rtos/app/tests -B /tmp/seagull-ecat-protocol-tests \
  -DCMAKE_C_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer -g'
cmake --build /tmp/seagull-ecat-protocol-tests
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir /tmp/seagull-ecat-protocol-tests --output-on-failure
```

测试分为协议、运行时和 ESI 三组，包含真实线程交错的故障插入、PWM 旧代次拒绝、超时关断、
FoE 提交/写入失败后重传、SDO Info 分片、EMCY 故障与恢复、轨迹握手、快停选项、跟随误差、
RAM 文件回滚、同步丢沿/积压以及 ESI 身份/映射一致性。另保留 10000 组畸形报文检查。

当前仍不声明：Complete Access、未知长度的分段下载、动态 PDO 重映射、HM/IP 模式、FoE BUSY、
EoE IP 控制服务，以及已通过 ETG CTT/实机一致性认证。
SDO Info 目前枚举内置字典；应用通过回调额外提供的对象需要另行扩展元数据目录。
实际板级参数、硬件调用者和 SII 未提供前，不能完成最终电机闭环和主站实机验证。
