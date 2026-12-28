# 构建环境与入口

`zephyr-4.3.2_rtos/build.sh` 按脚本自身的位置定位工程，不依赖特定用户名或外部工作区路径。可以在任意目录调用。

## 准备与构建

```sh
cd zephyr-4.3.2_rtos
python3 -m venv .venv
.venv/bin/python3 -m pip install \
  -r zephyr/scripts/requirements-base.txt \
  -r bootloader/mcuboot/scripts/requirements.txt
./build.sh
```

前三条命令仅首次准备环境时执行，需要访问 Python 软件源。已有完整 `.venv` 时直接运行 `./build.sh` 即可。该环境不提交到版本库。仍需预先安装 CMake、Ninja、DTC 和 Zephyr SDK；如果 Python 提示没有 venv 支持，应先安装系统的 `python3-venv`。

脚本默认激活工程 `.venv`，也可通过 `VENV_DIR` 指定其他虚拟环境。环境安装和依赖准备使用上面的命令；脚本只负责构建和输出镜像。

```sh
# 使用已有环境和 SDK。
VENV_DIR=/path/to/venv ZEPHYR_SDK_INSTALL_DIR=/path/to/zephyr-sdk ./build.sh

# 在独立目录完整重编译，避免影响其他构建产物。
BUILD_DIR=/tmp/gd32-build PRISTINE=always ./build.sh
```

不指定 SDK 时，优先尝试 `$HOME/zephyr-sdk-0.17.4`，其余交给 Zephyr 的 SDK 查找机制。默认使用 `-p auto` 增量构建；`PRISTINE=always` 会重新生成指定构建目录。

普通构建输出 `build/merged.hex`，同时复制为 `build/gd32_rtos_v0.0.0.1.hex`。通过 `BUILD_DIR`、`APP_VERSION` 可更改目录和版本文件名。脚本只编译，不刷写设备。

构建入口已使用工程本地 Python 环境验证 MCUboot、应用及合并镜像输出。

## OTA 构建

脚本 `--` 后的参数原样传给 CMake。OTA 仍是显式选择，需按 [OTA 实现说明](ethercat_ota_implementation.md) 提供签名密钥、可信策略与 MCUboot 模块参数；持久化模式另见 [分区迁移与构建说明](ethercat_ota_persistence.md)。不要将普通构建产物当作支持 OTA 的固件。

OTA 配置不生成 merged.hex，脚本会提示独立镜像所在目录。用于不同启动模式的构建应指定不同 `BUILD_DIR`，或显式重新构建，避免混用旧产物。
