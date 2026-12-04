# gaokun3-drivers

Huawei MateBook E Go (SC8280XP / `gaokun3`) Linux 用户态硬件驱动与守护进程合集。

## 组件说明

- **`stylus/`** — M-Pencil 手写笔守护进程（`gk3pend`）
  - 从 `/dev/gk3_pen` 读取手写笔原始数据并求解坐标/倾角/按键，通过 uinput 注入事件，支持通过 `/run/gk3_pen_rot` 动态同步屏幕旋转。
- **`sensors/`** — SLPI 传感器代理（`gk3-sensor-proxy`、`ssc_test`）
  - 通过 Hexagon FastRPC / Qualcomm SEE (SSC) 读取加速度计与方向，提供 `net.hadess.SensorProxy` D-Bus 接口，并同步 `/run/gk3_pen_rot`。
  - `sensors/patches/hexagonrpc-strip-cr.patch`：修复 Windows 构建的 SLPI 固件路径段末尾 `\r` 的 `hexagonrpc` 补丁。
- **`fingerprint/`** — Goodix GDIX5125 指纹服务（`gk3-fprintd`、`gk3-fp-test`）
  - 基于内核 `/dev/gaokun3_fpcmd`（QSEE 通道）实现的 `net.reactivated.Fprint` D-Bus 守护进程及测试工具。

## 构建

```bash
make
```

清理构建产物：

```bash
make clean
```
