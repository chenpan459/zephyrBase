# EtherCAT OTA 模块实现与使用

本轮实现对应 [升级设计方案](ethercat_firmware_update.md)。已编写状态机、流式 Flash 后端、签名验证、激活/确认接口、MCUboot 产品策略钩子及打包工具。默认应用仍不猜测板级配置，OTA 为显式选择功能，未进行烧录或实机断电试验。

跨断电续传、双区持久化审计及专用 256 KiB 镜像槽布局已补齐，详见 [OTA 持久化说明](ethercat_ota_persistence.md)。以下基础流程默认指原 384 KiB、非持久化配置；持久化配置使用 download.req 替代无条件 prepare。

## 1. 源码与调用关系

| 文件 | 实际职责 |
|---|---|
| [ecat_ota.c](../src/ota/ecat_ota.c) | 无操作系统依赖的升级状态、会话、白名单文件和请求绑定 |
| [ecat_ota_image.c](../src/ota/ecat_ota_image.c) | MCUboot 格式边界、受保护产品元数据、摘要及签名接口 |
| [ecat_ota_zephyr.c](../src/ota/ecat_ota_zephyr.c) | 工作队列、备用 Flash、Mbed TLS P-256 验证、硬件看门狗和 SDO/FoE 回调 |
| [ecat_ota_store.c](../src/ota/ecat_ota_store.c) / [ecat_ota_journal.c](../src/ota/ecat_ota_journal.c) | 扇区检查点、恢复与双区审计提交/回收 |
| [boot_policy.c](../modules/ota_boot/boot_policy.c) | Bootloader 产品策略检查，之后继续 MCUboot 原生签名验证 |
| [ota_package.py](../tools/ota_package.py) | 调用原生 imgtool 签名、导出公开策略和生成激活/确认记录 |

```text
main → 板级 configuration → runtime_hooks.bind_mailbox
  → ecat_ota_zephyr_init：注册复合邮箱回调，启动 Flash 线程和看门狗

通信线程
  → ecat_ota_zephyr_poll：收取工作结果、刷新实际状态、处理期限
  → mailbox_poll → SDO 0x2002 / FoE 文件回调
      → 核心校验状态与偏移 → 将数据复制到固定队列

Flash 线程
  → 预擦除 slot1 → 流式写入 → flush → 回读、产品检查与验签
  → 结果队列 → 通信线程公布 VALIDATED

activate.req 最后 ACK 被主站读取
  → mailbox file_acknowledged → 激活工作任务
  → boot_request_upgrade(TEST) → 完成结果 → sys_reboot

新应用试运行
  → 验证当前镜像及本地 health_check
  → 主站发送 confirm.req → boot_write_img_confirmed
  → 保持维护锁，等待主站明确 release
```

SDO/EoE 原回调由复合上下文转发；OTA 接管 FoE 文件服务，与已注册的其他文件后端冲突时初始化失败，不悄悄覆盖。

## 2. 板级必须提供的配置

启用 `CONFIG_APP_ECAT_OTA` 后，应用组合层必须通过
`ecat_ota_zephyr_bind()` 生成 `ecat_runtime_hooks`，并将其设置到
`ecat_lan9252_config.services`。EtherCAT 核心只依赖通用运行时 hook，不直接
include OTA 实现。OTA 配置类型和绑定函数见
[ecat_ota_zephyr.h](../src/ota/ecat_ota_zephyr.h)，通用 hook 契约见
[ecat_runtime_hooks.h](../src/interfaces/ecat_runtime_hooks.h)。

板级组合层的绑定顺序如下；`hooks` 必须在 `ecat_lan9252_initialize()` 返回前保持
有效，通常作为板级静态对象保存：

```c
static struct ecat_runtime_hooks hooks;
static struct ecat_ota_platform_config ota_config = {
        .policy = OTA_TRUST_POLICY,
        .password = ECAT_FOE_PASSWORD,
        .boot_configuration_verified = true,
        .health_check = board_health_check,
};

ecat_ota_zephyr_bind(&ota_config, identity.vendor_id,
        identity.product_code, identity.serial_number, &hooks);
config.services = &hooks;
ecat_lan9252_initialize(&config);
```

`ecat_lan9252` 会在绑定邮箱时把维护端口注入 OTA；板级代码不应自行修改
`ecat_output_guard` 或 OTA 内部状态。

| 字段 | 要求 |
|---|---|
| `policy.vendor/product` | 与 EtherCAT 实际设备身份一致 |
| `policy.hardware` | 实际板级硬件版本 |
| `policy.boot_version` | 已部署引导程序的兼容版本约定 |
| `policy.parameter_abi` | 参数兼容版本 |
| `policy.security_floor` | 当前可信策略接受的安全计数下限 |
| `policy.public_key` | 65 字节 SEC1 未压缩 P-256 公钥 |
| `policy.key_hash` | 同一公钥 SPKI DER 的 SHA-256，须与 Bootloader 一致 |
| `password` | FoE 访问参数，不能作为安全签名替代品 |
| `boot_configuration_verified` | 仅在核实实际 MCUboot 模式、密钥及分区后置 true；软件不自动证明此事实 |
| `health_check/context` | 板级有限耗时检查，成功返回 0；须涵盖有效反馈、电压和设备准备状态 |

板级可使用打包工具导出的 `ecat_ota_trust_policy` 初始化策略；公开配置头不能包含私钥。厂商身份、PWM、编码器和电机参数仍通过原板级强实现提供。

维护申请先在输出保护自旋锁内检查栅极已关闭、实际速度处于停机窗口，再锁住 PWM 许可。准备失败仍保留维护锁。旧命令、故障复位或新的 PDO 都不能绕过维护锁；只有无未完成工作时的显式 release 才能解除，解除本身也不会打开栅极。

## 3. 构建与首次部署

### 3.1 配置文件

- [ota.conf](../ota.conf)：应用 Flash、镜像管理、P-256/SHA-256、看门狗及 OTA。
- [ota.overlay](../ota.overlay)：GD32 内置 FWDGT，提供 chosen 与 watchdog0 别名。
- [ota_sysbuild.conf](../ota_sysbuild.conf)：scratch 交换和 ECDSA-P256，覆盖默认的 overwrite 选择。
- [ota_mcuboot.conf](../ota_mcuboot.conf)：主槽校验、访问钩子、3 个镜像扇区及看门狗支持。
- [ota_boot 模块](../modules/ota_boot/CMakeLists.txt)：拒绝无策略、错误启动模式或信任公钥不匹配的 Bootloader 构建。

板级共用 DTS 已在 `0x080E0000` 增加 128 KiB scratch 定义，原 boot/storage/slot0/slot1 地址未移动。默认 `sysbuild.conf` 的覆盖策略未自动修改，普通构建不自动变成 OTA 构建。

默认每个槽末尾保留 4096 字节，接收上限为 `384 KiB - 4096`。该约束对应本方案的 3 扇区 scratch 配置；修改镜像槽、扇区上限、对齐或 trailer 设置后须重新核对。

### 3.2 完整构建示例

以下在 `zephyr-4.3.2_rtos` 目录运行。`/secure/release/` 是需要替换的真实发布配置路径，不随仓库提供密钥。

先从发布公钥生成固定的设备信任配置，不需要先构建固件。在仓库根目录执行，替换实际数值：

```sh
python3 zephyr-4.3.2_rtos/app/tools/ota_package.py trust \
  --public-key /secure/release/public.pem \
  --trust-header /secure/release/ota_trust.h \
  --public-der /secure/release/public.der \
  --vendor ACTUAL_VENDOR --product ACTUAL_PRODUCT --hardware ACTUAL_HARDWARE \
  --boot-version ACTUAL_BOOT_ABI --parameter-abi ACTUAL_PARAMETER_ABI
```

再准备 MCUboot 的附加 `trust.conf`：

```ini
CONFIG_APP_ECAT_OTA_TRUST_HEADER="/secure/release/ota_trust.h"
```

再构建：

```sh
west build --sysbuild -d /tmp/seagull-ota-release -b gd32f470vgh app -- \
  -DBOARD_ROOT="$PWD/app" \
  -DAPP_ECAT_OTA_PROFILE=ON \
  -DSB_EXTRA_CONF_FILE=ota_sysbuild.conf \
  '-DSB_CONFIG_BOOT_SIGNATURE_KEY_FILE="/secure/release/signing.pem"' \
  -Dmcuboot_EXTRA_ZEPHYR_MODULES="$PWD/app/modules/ota_boot" \
  "-Dmcuboot_EXTRA_CONF_FILE=$PWD/app/ota_mcuboot.conf;/secure/release/trust.conf" \
  -Dmcuboot_EXTRA_DTC_OVERLAY_FILE="$PWD/app/ota.overlay"
```

使用装有 Zephyr 和 MCUboot Python 依赖的已激活环境。发布系统内的签名密钥须与公开策略匹配；构建检查会拒绝不一致情况。

**该构建生成的默认 `zephyr.signed.bin` 可能没有本项目受保护策略 TLV，不能直接当作 OTA 文件。** 应继续使用第 4 节工具生成最终发布镜像。OTA profile 不自动生成原 `merged.hex`，避免把缺少策略字段的通用签名应用误作为完整发布包。

首次部署必须把匹配的 Bootloader、带策略的应用和初始确认状态按工厂流程一起处理；不能只刷应用就改变旧引导程序的覆盖策略。初始已知良好镜像应在工厂完成确认。FoE 白名单不支持 Bootloader 自更新。

## 4. 发布签名镜像

在仓库根目录执行，参数均需替换成真实配置：

```sh
python3 zephyr-4.3.2_rtos/app/tools/ota_package.py sign \
  --input /tmp/seagull-ota-release/app/zephyr/zephyr.bin \
  --key /secure/release/signing.pem \
  --output /release/app.signed.bin \
  --trust-header /release/ota_trust.h \
  --public-der /release/public.der \
  --version 1.2.0+7 \
  --vendor ACTUAL_VENDOR --product ACTUAL_PRODUCT --hardware ACTUAL_HARDWARE \
  --min-boot ACTUAL_BOOT_ABI --counter RELEASE_COUNTER \
  --parameter-abi ACTUAL_PARAMETER_ABI
```

大写字段为说明性占位符，须替换为十进制或 `0x` 数值。默认输入是 Zephyr 生成的、预留 512 字节全零镜像头的 binary；无预留头的文件须显式使用 `--pad-header`。工具不覆盖任何已有输出。

工具生成 MCUboot custom protected TLV `0x00A0`：

```text
偏移  大小  内容
0      4   "ECAT"
4      2   格式版本 1，小端
6      2   元数据长度 32
8      4   Vendor ID
12     4   Product Code
16     4   Hardware revision
20     4   最低引导兼容版本
24     4   安全计数，与标准 SEC_CNT TLV 一致
28     4   参数 ABI
```

同时要求标准 SHA-256、可信 key hash 和 ECDSA 签名 TLV。暂不接受加密、压缩、其他签名算法、未知 TLV 组合或填满槽的 padded 文件。向 FoE 下载 `app.signed.bin`，不传 HEX 或 merged 文件。

`ota_trust.h` 用于设备信任配置，不是收到新镜像后自动导入的信任根；发布新版本不应自动替换已部署设备的公钥、硬件身份或引导版本。Bootloader 和应用实际配置必须一致。

## 5. 主站接口

### 5.1 PRE-OP 的厂商 SDO

`0x2002` 不进入固定 PDO。读写按小端进行：

| 子索引 | 类型/权限 | 含义 |
|---|---|---|
| 0 | uint8，只读 | 最大子索引 12 |
| 1 | uint32，PRE-OP 只写 | 1=准备备用槽；2=中止；3=解除维护锁 |
| 2 | uint32，只读 | 状态枚举 |
| 3 | uint32，只读 | 当前会话 |
| 4 | uint32，只读 | 已接收/入队字节数 |
| 5 | uint32，只读 | 已写入字节数；验证完成后为完整文件长度 |
| 6 | int32，只读 | 负 errno，0 表示尚无错误 |
| 7 | uint32，只读 | 维护锁 |
| 8 | uint32，只读 | 镜像最大接收长度 |
| 9/10 | uint32，只读 | 持久化检查点/完整文件长度，未启用时为零 |
| 11/12 | uint32，只读 | 持久化日志序号低/高 32 位 |

状态枚举依次为：0 IDLE、1 PREPARING、2 READY、3 RECEIVING、4 VERIFYING、5 VALIDATED、6 ACTIVATION_REQUESTED、7 ACTIVATING、8 PENDING_REBOOT、9 TEST_BOOT、10 CONFIRMING、11 CONFIRMED、12 FAILED、13 ABORTED；持久化模式追加 14 RECOVERING、15 RESUMABLE、16 SUSPENDING、17 ABORTING、18 RELEASING。

### 5.2 FoE 文件

| 文件 | 操作 | 条件 |
|---|---|---|
| `app.signed.bin` | 下载 | READY、维护锁、停机、PRE-OP 或 BOOTSTRAP |
| `update-status.json` | 上传到主站 | 串行读取固定快照，包含会话、身份、进度、错误、版本和镜像 digest |
| `activate.req` | 下载 | VALIDATED；必须匹配设备/会话/digest |
| `confirm.req` | 下载 | 新镜像 TEST_BOOT、本地健康检查通过、PRE-OP |

状态文件无密钥信息。一次只打开一个文件，不能在仍进行镜像下载时同时读取状态文件。BOOTSTRAP 不提供 SDO，状态使用 FoE 查询。

主站完整流程：停机退出使能 → PRE-OP 写 prepare → 等待 READY → FoE 下载 → 等待 VALIDATED → 激活 → 重新识别设备 → 查询 TEST_BOOT → 本地及主站检查 → 确认 → 查询 CONFIRMED → 显式 release → 重新执行运行使能序列。

若主站/SII 暂未完成 BOOTSTRAP 配置，可在保持维护锁的 PRE-OP 使用同样的 FoE 服务。现有 ESI 生成器仍是集成初稿，正式 BOOTSTRAP 的 ESI/SII 邮箱参数和目标主站互操作须另行确认。[Beckhoff Bootstrap 邮箱设置说明](https://infosys.beckhoff.com/content/1033/tc3_io_intro/1358000651.html)

### 5.3 激活与确认请求文件

将刚从目标从站读取的状态保存为 JSON，再执行：

```sh
python3 zephyr-4.3.2_rtos/app/tools/ota_package.py control \
  --action activate --status /tmp/device-status.json --output /tmp/activate.req

# 新固件重启后必须重新读取状态，再生成确认文件。
python3 zephyr-4.3.2_rtos/app/tools/ota_package.py control \
  --action confirm --status /tmp/new-device-status.json --output /tmp/confirm.req
```

记录为 52 字节：4 字节 `OTA1` 或 `OTC1`，再依次为小端 uint32 的 session/vendor/product/serial，最后为 32 字节已验证镜像摘要。重启后会话重新建立，不能重用旧确认文件。会话种子用于防止误用，不是密码学认证 nonce。

多个从站逐台指定目标和读取状态，禁止复用同一激活记录。新从站身份和站地址应在重连后再次核对。

## 6. 超时、断电和实现边界

- 工作线程使用固定容量队列；队列满返回 `-EAGAIN`，FoE 暂缓 ACK 并重试。最后 flush 入队也可暂缓，已接纳的最后一包不会重复写入。
- 支持延迟 ACK，不宣称已实现完整 FoE BUSY 交互。须验证实际主站超时与 EEPROM/邮箱配置。
- 每个擦除扇区之间喂硬件看门狗，默认 16 秒；无工作进展 30 秒或试运行未确认 60 秒时请求复位。时间通过 Kconfig 配置，仍需实测最长擦写和时序。
- Flash 擦写是否阻塞同 Bank 取指和邮箱，必须实际测量；后台线程不保证硬件可并行执行。
- 所有未标记 TEST 的部分下载都不会触发启动。交换恢复、确认和回滚元数据由 MCUboot 管理，不自行复制主槽。
- 原非持久化配置不写已有 storage，断网/断电后从头下载；启用持久化配置时，使用独立双区日志和扇区检查点恢复，见持久化说明。两种配置都不覆盖原 storage。
- `security_floor` 是已部署策略下限，没有冒充 OTP/可信单调计数器。硬件防降级计数和不可逆参数迁移仍需专项实现。
- 没有独立 EtherCAT 救援 Bootloader；应用和回滚镜像均不可用时使用本地恢复路径。
- 设备物理身份、真实签名密钥、健康检查和看门狗接入没有测试默认值。未验证实际启动配置时不启用 OTA。

## 7. 验证方式

主机测试在原 EtherCAT/FOC 回归之外新增 `ota`、`ota_package`：

- OpenSSL 生成临时测试密钥并执行真实签名/验证，测试损坏、截断、错误型号和安全下限。
- 状态机测试未停机拒绝、维护锁、未完成工作禁止 release、错误会话、试运行确认及激活 ACK 门控。
- 假 ESC 寄存器模型验证 FoE 队列背压、finish 重试和邮箱 Repeat：旧 ACK 重放不会激活。
- 真实仓库 imgtool → 发布工具 → C 验证器互操作，拒绝覆盖文件和错误公钥配置。

测试依赖主机 OpenSSL 开发库、Python cryptography 及 MCUboot/imgtool 的 Python 依赖；执行方式沿用 `app/tests` CMake/CTest，可启用 AddressSanitizer 和 UBSan。

含持久化回归的 7 组 CTest 已在 ASan/UBSan 下全部通过。持久化 MCUboot＋应用 Sysbuild、持久化 OTA＋EoE 应用及旧 OTA 配置均编译通过，断电注入覆盖说明见 [持久化文档](ethercat_ota_persistence.md)。组合构建使用仅保存在临时目录的测试密钥，不是生产签名产物。

编译和主机测试不能证明实际 Flash 断电恢复、硬件关断或主站兼容性。部署前必须在目标板执行设计方案中的断电、看门狗、回滚和多从站测试。
