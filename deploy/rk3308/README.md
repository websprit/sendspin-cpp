# RK3308 音箱端 (`sendspin_speaker`) 上板部署指南

## 1. 极简 Player-Only + ALSA 交叉编译

### 方式 A：在 Apple Silicon Mac 上使用官方 Buildroot SDK（`arm-buildroot-linux-gnueabihf` 32-bit armhf）

利用 [Dockerfile.buildroot-sdk](Dockerfile.buildroot-sdk) 与 OrbStack（`linux/amd64`）将官方 SDK 打包进本地 ext4 镜像并一键交叉编译：

```bash
# 从仓库根目录运行（首次会自动构建 rk3308-buildroot-sdk:local 镜像并完成 relocate-sdk.sh）
scripts/build_rk3308_armhf.sh \
  --sdk-tarball ./arm-buildroot-linux-gnueabihf_sdk-buildroot.tar.gz \
  --out-dir ./output/rk3308-armhf
```

> 实测产出 32-bit ARMv8-A 硬浮点 ELF（`arm-buildroot-linux-gnueabihf`，strip 后仅 **486 KB**），动态依赖仅 `libasound.so.2`、`libstdc++.so.6`、`libm.so.6`、`libgcc_s.so.1`、`libc.so.6`、`ld-linux-armhf.so.3`（100% 匹配板端 SDK sysroot）。

### 方式 B：在原生 Linux ARM64 环境中编译（`aarch64`）

```bash
cmake -G Ninja -S sendspin-cpp -B build-rk3308 \
  -DCMAKE_BUILD_TYPE=Release \
  -DSENDSPIN_MINIMAL_PLAYER_PROFILE=ON \
  -DSENDSPIN_BUILD_SPEAKER_DAEMON=ON \
  -DBUILD_EXAMPLES=OFF \
  -DSENDSPIN_BUILD_TESTS=OFF \
  -DENABLE_WERROR=ON
cmake --build build-rk3308 -j
strip build-rk3308/examples/speaker_daemon/sendspin_speaker
```

## 2. 板端安装（支持 3 种固件形态）

- **标准 systemd 固件**：
  ```bash
  sudo bash install-rk3308.sh --bin ./sendspin_speaker --init systemd
  ```
- **Buildroot SysVinit 固件**（`/etc/init.d/S90sendspin-speaker`）：
  ```bash
  sudo bash install-rk3308.sh --bin ./sendspin_speaker --init sysv
  ```
- **只读 rootfs + 可写 `/userdata` 分区**：
  ```bash
  bash install-rk3308.sh --bin ./sendspin_speaker --init userdata
  ```

## 3. 立体声对箱配置样例

- 左箱 `/etc/default/sendspin-speaker`：
  `CLIENT_ID="rk3308-living-left"`、`CHANNEL_ROLE="left"`、`ALSA_DEVICE="hw:0,0"`（或板端 `rkstudio`）
- 右箱 `/etc/default/sendspin-speaker`：
  `CLIENT_ID="rk3308-living-right"`、`CHANNEL_ROLE="right"`、`ALSA_DEVICE="hw:0,0"`（或板端 `rkstudio`）
- 两箱共用 `PERIOD_FRAMES=768`、`PERIODS=4`、`RT_PRIORITY=65`、`SOFTWARE_VOLUME=1`。

## 4. 上板现场验收 Checklist

1. **RT 调度生效**：启动日志应出现 `[rt] promoted audio thread to SCHED_FIFO priority=65`；
2. **ALSA 硬件时间戳**：日志应打印 `[alsa] opened '...': 48000Hz 2ch 16-bit period=768 buffer=3072 start_threshold=1536`，且不出现 `monotonic htimestamp unavailable` 告警；
3. **UDP 4-Timestamp 校时**：日志应出现 `UDP 4-timestamp sync started -> <NAS_IP>:8928`；
4. **声学同步实测**：在两箱中点摆放麦克风录制 440/880 Hz 250 ms 脉冲 WAV，使用 `scripts/rk3308_field_diag.py` 巡检在线状态与声道角色，并通过脉冲互相关验证左右声学到达时差 `≤ ±0.5 ms`。
