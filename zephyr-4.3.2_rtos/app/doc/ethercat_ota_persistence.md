# OTA 跨断电续传与持久化审计

本文对应新增的 `CONFIG_APP_ECAT_OTA_PERSISTENT` 功能。基础收发、签名和激活接口见 [OTA 实现说明](ethercat_ota_implementation.md)。本功能使用专用 Flash 日志，不复用电机参数区、MCUboot trailer 或 scratch 保存日志。

## 1. 已实现的行为

- 下载前绑定完整文件长度、SHA-256、设备身份、Flash 布局及当前会话。
- 在完整擦除单元提交后保存前缀摘要和检查点；重启后先验证，再允许续传。
- 丢弃没有检查点覆盖的尾部，重新擦除后只接收文件后缀。
- 两个独立日志区轮换，正文、CRC、提交标记按顺序写入；回收期间保留旧的有效记录。
- 记录下载、恢复、检查点、校验、激活意图、pending、试运行、确认、取消、失败、解除维护和启动结果。
- 通过 FoE 导出一致的原始日志快照，并提供主机 JSON 解码工具。
- 持久化布局标识进入签名保护元数据，应用和 MCUboot 都检查，避免装入使用旧分区表的固件。

“已接收”“已写入”和“可跨断电保留”是三个不同进度，只有最后一项可作为续传起点。FoE ACK 仍表示本次数据已接纳，不承诺该包已经形成持久化检查点。

## 2. 专用 Flash 布局与迁移

原 1 MiB 布局没有两个空闲的独立擦除区，因此新增显式选择的 [ota_durable.overlay](../ota_durable.overlay)：

| 区域 | 绝对地址，含两端 | 大小 |
|---|---|---|
| MCUboot | `0x08000000～0x0800FFFF` | 64 KiB |
| 原 storage 参数区 | `0x08010000～0x0801FFFF` | 64 KiB |
| slot0 | `0x08020000～0x0805FFFF` | 256 KiB |
| slot1 | `0x08060000～0x0809FFFF` | 256 KiB |
| scratch | `0x080A0000～0x080BFFFF` | 128 KiB |
| ota_journal0 | `0x080C0000～0x080DFFFF` | 128 KiB |
| ota_journal1 | `0x080E0000～0x080FFFFF` | 128 KiB |

每个 journal 独占一个可独立擦除的扇区。slot 尾部仍保留 4096 字节，签名文件接收上限为 **252 KiB**，包含镜像头和 TLV。应用代码偏移仍为 `0x08020000`，但备用槽、scratch 和镜像大小均已改变。

旧 384 KiB 布局保持可选，默认构建不会自动迁移。持久化布局标识为 `0x00020001`，旧布局为 0。应用和 Bootloader 对实际分区地址都有构建检查，运行时还会核对日志区的擦除和写入对齐。

**首次迁移需要本地更新匹配的 MCUboot 和应用，并初始化专用日志区。** 新日志地址可能包含旧布局的备用镜像或 scratch 数据，不能只通过旧版应用 OTA 替换新应用就认定迁移完成。工厂流程须核对镜像大小，保留原 storage，并将新的 journal 区准备为空白。软件遇到未知格式或找不到有效基线的非空日志区会拒绝升级，不自动擦除。

初始化首条启动锚点完成后才开放下载。若首次初始化锚点本身断电且没有任何有效记录，设备仍保持禁止输出，需要检查/重新初始化专用日志区；该阶段没有已接受的升级数据可续传。

## 3. 续传检查点为何是 128 KiB

当前板级 Flash 的镜像区采用 128 KiB 擦除单元。512 字节写缓冲只负责编程对齐，不能因此把 512 字节当成可恢复检查点。

假设已经完整写入前 128 KiB，并又接收了 20 KiB，此时断电可能留下半写入的 Flash 字。恢复流程为：

```text
读取最近一条完整日志
  → 确认设备身份、布局、长度和检查点边界
  → SHA-256(Flash[0:128 KiB]) 与日志中的 prefix_hash 比较
  → 等待主站明确发送匹配的 download.req
  → 先提交 RESUME 记录
  → 擦除 [128 KiB:slot1 末尾]，保留前缀
  → 从文件偏移 128 KiB 开始接收后缀
```

不直接在半写入的字上重写，也不擦除已提交的前缀。每次 Flash 块写入后回读比较；跨越擦除单元边界后计算前缀摘要，再提交检查点。日志提交失败时，不提高可恢复偏移。

具体限制：

- 小于 128 KiB 的文件，中途断电时检查点可能仍为 0，需要重传完整文件。
- 大于 128 KiB 的文件，可保留已经提交的完整前缀，最多丢弃当前未完成扇区的数据。
- 文件已完整验证并提交 VALIDATED 记录后，允许非扇区对齐的最终长度作为完成点；重启后重新校验整个文件和签名，再恢复 VALIDATED。
- 若文件恰好在检查点结束，但还未完成最后验证，主站可以发送空后缀，通过 FoE 的零长度结束包触发完整校验。
- 前缀损坏、文件不一致、偏移过期或布局不同均拒绝续传；需要诊断或明确开始新下载。

## 4. 新下载与断电续传流程

### 4.1 先提供下载描述

持久化模式不再使用 `0x2002:1=1` 无条件擦槽；该命令返回不支持。主站先读取 `update-status.json`，再通过工具生成 `download.req`：

```sh
# 新下载：在仓库根目录执行。
python3 zephyr-4.3.2_rtos/app/tools/ota_package.py download \
  --status /tmp/device-status.json --image /release/app.signed.bin \
  --request /tmp/download.req --payload /tmp/payload.bin

# 断电或断网后，重新读取该从站状态，再生成续传请求和后缀。
python3 zephyr-4.3.2_rtos/app/tools/ota_package.py download \
  --status /tmp/recovered-status.json --image /release/app.signed.bin \
  --request /tmp/resume.req --payload /tmp/tail.bin --resume
```

工具拒绝不同文件、错误前缀、过期状态和已有输出文件。`--resume` 使用设备检查点计算本地前缀摘要并比较，不直接相信一个未经核对的偏移。

`download.req` 固定为 108 字节：

| 偏移 | 字段 |
|---|---|
| 0～3 | `OTD1` |
| 4～7 | uint32 协议版本 1 |
| 8～11 | 本次查询得到的会话 |
| 12～27 | Vendor、Product、Hardware、Serial，各 uint32 |
| 28～31 | 完整 signed.bin 长度 |
| 32～63 | 完整 signed.bin 的 SHA-256 |
| 64～67 | 布局标识 |
| 68～71 | 0=新下载，1=恢复 |
| 72～75 | 期望检查点 |
| 76～107 | 本地文件在该检查点之前的 SHA-256 |

所有整数为小端。完整文件摘要与 MCUboot 内层镜像摘要不同，不能用 `status.digest` 替代 `file_hash`。

### 4.2 主站实际操作

1. 电机停机、退出使能，将目标从站置 PRE-OP；板级健康检查须确认反馈有效。
2. 读取状态，等待 `busy=false`。重启时先等待 RECOVERING 结束。
3. 用上述工具生成请求，将其下载到从站文件名 **`download.req`**。本地主机文件可以叫 resume.req，但远端白名单名称仍是 download.req。
4. 等待 PREPARING 结束；新下载/未完成恢复进入 READY。若恢复了已经完成的镜像，可直接得到 VALIDATED，跳过数据上传。
5. 向远端 **`app.signed.bin`** 下载工具生成的 payload.bin 或 tail.bin。不要在非零检查点恢复时重新发送完整文件。
6. 等待 VALIDATED，再沿用 `activate.req`、重启、`confirm.req` 和显式 release 流程。

每次 FoE 会话仍从 DATA 1 开始，网络内偏移从零重新计数；服务端把该会话的偏移加到已核对的检查点。这是项目级续传约定，不宣称 FoE 标准本身提供任意偏移续传。

断网、邮箱超时、AL 退回 INIT 等导致文件关闭时，服务端异步暂停，排空旧工作后进入 RESUMABLE；不是立即擦掉候选。用户明确执行取消命令则写入 ABORT，关闭该候选的续传资格。

## 5. 新增状态和进度

状态枚举在原有 0～13 后追加：14 RECOVERING、15 RESUMABLE、16 SUSPENDING、17 ABORTING、18 RELEASING。取消和解除维护现在要先完成持久化任务，再公布完成状态。

JSON 新增字段：

| 字段 | 含义 |
|---|---|
| `persistent` | 是否启用持久化 |
| `hardware/layout` | 设备硬件及签名布局标识 |
| `total/file_hash` | 整个下载文件的长度和摘要 |
| `checkpoint/prefix_hash` | 可跨断电恢复的字节数及前缀摘要 |
| `sequence` | 最近完成的持久化记录序号 |
| `busy` | 有未完成工作或暂停请求，不应据此状态生成续传负载 |
| `resume_available` | 持久化候选允许请求恢复；仍需通过文件、前缀及启动状态校验 |

`received` 为接收/入队进度，`written` 为已经编程的文件字节数，`checkpoint` 才是恢复边界。前两者可在重启或暂停后回退到检查点。

`0x2002` 最大子索引扩展到 12：9 为 checkpoint、10 为 total、11/12 为日志序号低/高 32 位。跨两次 SDO 读取序号可能变化，需一致快照时使用 JSON 文件。

## 6. 日志如何抵抗断电

每条记录 256 字节，含设备身份、文件标识、检查点、前缀摘要、新旧镜像摘要、版本、错误、启动标志、uptime 和全局 64 位序号。

```text
0～243    正文和保留字段
244～247  正文 CRC32
248～255  独立提交标记 OTACOMM1
```

先写正文及 CRC，回读一致后再写提交标记，再回读确认。半写入的槽位不能复用，重启扫描时跳过，后续写下一个空槽。

日志区空间不足时：擦除另一个旧区 → 将当前最新记录复制为同序号锚点并完整提交 → 切换写区 → 写入新序号记录。切换前始终保留旧区的最新记录。两个区出现相同锚点时，解码器去重。

下载准备阶段预留 16 个日志槽位，需要时提前回收，避免在正常 DATA 传输期间因为日志区满而执行 128 KiB 长擦除。每个下载不是按 FoE 包逐条记日志，可减少擦写和容量消耗。

日志为有界循环保留，最多占用两个 128 KiB 区域，旧历史会被回收，不是永久无限档案。工具报告保留起点、回收造成的历史截断、记录缺口、半写入及 CRC 损坏。

CRC 用于检测存储错误和半写入，不是签名或防篡改审计证明；固件真实性始终由 MCUboot 签名机制负责。记录时间是该次启动内的 uptime，跨启动排序依靠持久化序号，未假设板卡有可信 RTC。

## 7. 激活、确认及启动结果对账

激活仍等待最后 ACK 被主站读取。随后先提交 ACTIVATE_INTENT，再写 MCUboot TEST 标记，再记录 PENDING。确认时先记录 CONFIRM_INTENT，再写 confirmed，最后记录 CONFIRMED。

若启动标记已经写入，但后续审计写入失败，不能再解除维护并继续下载；设备复位后以实际 MCUboot 状态和实际主槽校验结果对账。

恢复逻辑明确区分：

- 新镜像未确认：记录 TEST_BOOT，保持维护锁，禁止把 slot1 中的旧镜像当下载缓存读取/擦除。
- 新主槽已经确认，但确认后的日志还没写完：根据实际主槽补记 CONFIRMED。
- 曾观察到 TEST_BOOT，之后实际运行旧镜像：记录 BOOT_OLD 和“已观察试运行”标志。
- 只观察到激活意图，之后运行旧镜像：标记 OUTCOME_UNKNOWN。它可能在写 pending 前断电，也可能新镜像尚未来得及记日志就失败，不能伪造一个确定的回滚原因。

只有显式 release 完成持久化后，才解除软件维护锁。普通重启会恢复该许可决定；解除维护仍不代表自动打开栅极，运行需要重新执行状态机使能流程。

## 8. 导出并分析审计

在没有未完成 Flash 工作时，通过 FoE 读取远端文件 **`update-audit.bin`**，保存到本地主机，再运行：

```sh
python3 zephyr-4.3.2_rtos/app/tools/ota_package.py audit \
  --input /tmp/update-audit.bin --output /tmp/update-audit.json
```

文件为 32 字节头加两个日志区原始快照，总长 262176 字节。头包含记录大小、区大小、序号和扫描诊断。解码器验证提交标记、CRC、格式及序号，按序排列并去除回收锚点；同序号不同内容会报错。

一次只允许一个文件会话。审计文件打开期间，取消、解除维护和新下载等会改变日志的操作被拒绝；不会在导出过程中回收底层日志区。传输完成或取消后再执行其他命令。

## 9. 构建和签名

先用 [ota_package.py](../tools/ota_package.py) 的 trust 命令生成设备公钥策略，增加 `--layout 0x00020001`。签名应用时增加：

```text
--layout 0x00020001 --slot-size 262144
```

非零布局使用版本 2 的 protected TLV `0x00A0`，长度由 32 扩展到 36 字节，偏移 32 增加 uint32 layout。旧格式只允许布局 0。主站描述中的 layout 不能替代这一受签名保护字段。

在基础 OTA Sysbuild 命令中选择：

```text
-DAPP_ECAT_OTA_DURABLE_PROFILE=ON
```

该 profile 为应用选择 `ota.conf + ota_durable.conf`，并为应用和 MCUboot 选择同一个 `ota_durable.overlay`；同时为 Bootloader 添加 [ota_durable_mcuboot.conf](../ota_durable_mcuboot.conf)。仍需提供正确签名密钥、带布局的公开策略头，以及 ota_boot 模块，完整基础参数见 [实现说明](ethercat_ota_implementation.md)。

板级 `ecat_ota_platform_config` 还须把 `persistent_layout_verified` 置为已核实结果，且 `policy.layout` 为 `0x00020001`。该标志不是自动探测旧 Bootloader 的能力；只在实际共同迁移部署验证完成后设置。

## 10. 验证与实机验收

新增 [ota_persistence_test.c](../tests/ota_persistence_test.c)，使用 NOR 只允许 1→0 编程、必须整扇区擦除的模型，覆盖：

- 数据块、检查点正文/提交、GC 擦除及锚点的 5635 个逐字节切断位置，包括回收目标为空白和含旧有效记录两种情况。
- 重建全部 RAM 状态后校验前缀、擦除脏尾、续传并完成完整文件验证。
- 拒绝错误文件、旧偏移、前缀损坏、校验失败和明确取消后的候选。
- 冷启动、暂停、续传、激活、试运行、确认、解除维护及再次启动的状态链路。
- 新镜像试运行时不访问候选存储作为下载内容，保护实际 rollback 镜像。
- 确认前后断电的结果对账，以及不能确定原因时的审计标志。
- C 原始日志导出与 Python 解码互操作、回收锚点去重及损坏检测。

验证结果：启用 ASan/UBSan 的 7 组 CTest 全部通过，包含签名工具与 C 验证器、续传描述及审计文件解码互操作。GD32F470 的持久化 MCUboot＋应用 Sysbuild、持久化 OTA＋EoE 应用以及旧 384 KiB OTA 配置均编译通过，组合构建只使用临时测试密钥。

复现主机测试（需先安装实现说明中的主机依赖）：

```sh
cmake -S zephyr-4.3.2_rtos/app/tests -B /tmp/ecat-ota-tests \
  -DCMAKE_C_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer -g'
cmake --build /tmp/ecat-ota-tests -j 4
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir /tmp/ecat-ota-tests --output-on-failure
```

真实板卡必须补测棕断电、扇区擦写最坏时间、看门狗、主站超时和固件交换；软件故障注入不能代替电气断电实验。本次未刷写实机，也未执行生产分区迁移。
