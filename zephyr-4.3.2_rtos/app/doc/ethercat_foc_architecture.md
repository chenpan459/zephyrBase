# LAN9252、EtherCAT 与 FOC 调用架构

## 1. 运行架构

```text
EtherCAT 主站
    │
    │ 以太网帧 / EtherCAT Datagram
    ▼
LAN9252 ESC
    │
    │ SPI PDI
    ▼
lan9252.c
    │ 读写 LAN9252 寄存器、CSR 和过程 RAM
    ▼
ecat_esc.c
    │ 统一封装 ESC 读写接口
    ▼
ecat_lan9252.c
    │ ecat_lan9252_thread()，周期线程
    │
    ├─ ecat_al_poll()：校验配置、处理 AL Control、提交 AL Status
    ├─ ecat_mailbox_poll()：CoE/SDO、FoE、EoE 与 Repeat 握手
    ├─ SAFE-OP：ecat_drive_exchange_safe()，回传反馈但禁止运行
    ├─ ecat_drive_exchange()
    │    ├─ ecat_esc_read()
    │    ├─ ecat_rxpdo_unpack()
    │    ├─ ecat_drive_step()
    │    ├─ ecat_txpdo_pack()
    │    └─ ecat_esc_write()
    │
    └─ ecat_foc_bridge_update()
         └─ 生成 Id/Iq、速度和位置参考值
```

## 2. EtherCAT 周期交换

`ecat_lan9252_thread()` 是 EtherCAT 侧的周期线程。每个周期处理 AL 和邮箱，再读取 ADC、编码器和故障状态快照。SAFE-OP 使用安全交换接口；AL 状态允许输出且同步事件有效时才进行 OP 过程数据交换并发布 FOC 参考值。

`ecat_drive_exchange()` 从 ESC 过程 RAM 的 `rxpdo_address` 读取主站下发的 16 字节 RxPDO。 `ecat_rxpdo_unpack()` 按小端格式解析为以下字段。

| 字节 | 字段 |
| --- | --- |
| 0–1 | 控制字 `6040h` |
| 2 | 运行模式 `6060h` |
| 3 | 预留 |
| 4–7 | 目标位置 `607Ah` |
| 8–11 | 目标速度 `60FFh` |
| 12–13 | 目标转矩 `6071h` |
| 14–15 | 最大转矩 |

解析完成后，`ecat_drive_step()` 根据控制字推进 CiA402 状态机，并将实际位置、实际速度、实际转矩、状态字和错误码填入 TxPDO。最后通过 `ecat_txpdo_pack()` 打包，再写入 ESC 的 `txpdo_address`。

## 3. EtherCAT 命令到 FOC 参考值

EtherCAT 周期线程完成 PDO 解析后调用 `ecat_lan9252_process_foc_command()`。这个函数再调用 `ecat_foc_bridge_update()`。

```text
RxPDO.control_word
RxPDO.mode_of_operation
RxPDO.target_position
RxPDO.target_velocity
RxPDO.target_torque
        │
        ▼
ecat_foc_bridge_update()
        │
        ├─ CSP / Profile Position
        │    位置误差 → 目标速度 → 速度 PI → Iq
        │
        ├─ CSV / Profile Velocity
        │    目标速度 → 速度 PI → Iq
        │
        └─ CST / Profile Torque
             目标转矩 → Iq

Id 参考值当前为 0
Iq 参考值经过最大电流限制
```

计算出的 `struct ecat_motor_command` 通过命令快照由
`ecat_lan9252_get_foc_command()` 提供给 FOC 电流环。快照定义在
`src/interfaces/ecat_motor_snapshot.h`，运动线程负责发布，实时环只读取。

## 4. FOC 实时控制环

FOC 电流环应该由 PWM 更新中断或与 PWM 同步的高优先级任务调用。调用顺序如下。

```text
ADC 采样完成
    │
    ├─ foc_adc_convert()
    │    原始 ADC 计数 → ia、ib、ic、母线电压
    │
    ├─ foc_adc_filter_apply()
    │    可选的一阶低通滤波
    │
    ├─ 编码器读取
    │    机械位置 → 电角度
    │
    ├─ ecat_lan9252_foc_current_update()
    │    ├─ 检查 ADC 和母线故障
    │    ├─ ecat_lan9252_get_foc_command()
    │    ├─ foc_clarke()
    │    ├─ foc_park()
    │    ├─ d 轴 PI
    │    ├─ q 轴 PI
    │    ├─ foc_inverse_park()
    │    └─ foc_svpwm()
    │
    └─ 将 output.duty.a/b/c 写入三相 PWM
```

`ecat_lan9252_foc_current_update()` 计算后由输出仲裁器在同一个临界区中校验故障、命令代次及有效期，再调用 PWM/栅极回调。板级回调必须非阻塞、支持 ISR 调用。硬件过流和栅极驱动器保护仍需实际接线。

## 5. 反馈回传

FOC 侧得到编码器位置、速度和转矩估计值后，组装为 `struct ecat_drive_actuals`，调用 `ecat_lan9252_set_actuals()`。

```text
编码器 / 观测器 / 电流环
    │
    ▼
struct ecat_drive_actuals
    │
    ▼
ecat_lan9252_set_actuals()
    │
    ▼
下一个 EtherCAT 周期
    │
    ▼
ecat_drive_step()
    │
    ▼
TxPDO → LAN9252 → EtherCAT 主站
```

## 6. 启动顺序

```text
main()
  1. ecat_board_get_configuration()
     板级配置处于关闭状态的功率级、ADC、编码器和 PWM
     返回实际身份、FOC/运动参数、输出回调和可选邮箱后端
  2. ecat_lan9252_initialize()
     校验配置、注册各接口，再启动 LAN9252 服务
  3. 板级启动 ADC/PWM 实时控制环
```

默认弱板级配置函数返回 `-ENOSYS`，`main()` 会打印未配置并保持输出关闭。
保留的底层 `ecat_lan9252_start()` 可用于通信调试，但没有身份、FOC 配置和硬件回调时不允许进入 OP。
接入细节见 [功能完善与板级接入](ethercat_completion.md)。

## 7. 当前代码对应关系

| 功能 | 文件 |
| --- | --- |
| LAN9252 SPI 和 CSR 访问 | `src/ethercat/lan9252.c` |
| ESC 统一读写接口 | `src/ethercat/ecat_esc.c` |
| EtherCAT 周期线程 | `src/ethercat/ecat_lan9252.c` |
| PDO 字节解析和打包 | `src/ethercat/ecat_pdo.c` |
| CiA402 状态机 | `src/ethercat/ecat_cia402.c` |
| EtherCAT 到 FOC 目标转换 | `src/ethercat/ecat_foc_bridge.c` |
| ADC 校准和采样转换 | `src/foc/foc_adc.c` |
| Clarke、Park、PI 和 SVPWM | `src/foc/foc_control.c` |
| 位置和速度反馈计算 | `src/foc/foc_position.c` |
