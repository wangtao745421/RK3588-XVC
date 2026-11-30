# RK3588 XVC Server

在 RK3588 上用 GPIO 模拟 JTAG，实现 Xilinx Virtual Cable (XVC 1.0) 服务端。
Vivado 通过 TCP 2542 端口远程访问 FPGA 的 JTAG 链，可用于烧录 bitstream、连接 ILA 等调试核。

## 特性

- 标准 XVC 1.0 协议：`getinfo:` / `settck:` / `shift:`
- Linux GPIO v2 字符设备申请引脚，避免与其他驱动冲突
- **MMIO 快速路径**：直接映射 Rockchip GPIO 寄存器，每个 bit 仅需 2 次写 + 1 次读
  - 实测 TCK 周期约 **500 ns（~2 MHz）**，比纯 ioctl 方案（~200 kHz）快约 10 倍
  - 若 `/dev/mem` 不可用或 GPIO 版本不匹配，自动回退到 ioctl 路径
- systemd 服务：开机自启、崩溃自动拉起、内存锁定（`mlockall`）、降低 OOM 优先级
- 大向量支持：声明 1 Mbit，实际接受 4 Mbit（Vivado 访问 debug core 时会发送超过 64 Kbit 的向量）

## 硬件连接

在 RK3588 上，每个 GPIO bank 有 32 个引脚：`A0..A7 = 0..7`，`B0..B7 = 8..15`，以此类推。

| JTAG 信号 | RK3588 GPIO | gpiochip3 line | 全局 GPIO 编号 |
|---|---|---|---|
| TCK | GPIO3_B1 | 9 | 105 |
| TMS | GPIO3_A7 | 7 | 103 |
| TDI | GPIO3_B0 | 8 | 104 |
| TDO | GPIO3_A3 | 3 | 99 |

使用前请确认这四个引脚没有被其他驱动占用，pinmux 为 GPIO 功能：

```bash
grep -E 'gpio3-(3|7|8|9)\):' /sys/kernel/debug/pinctrl/pinctrl-rockchip-pinctrl/pinmux-pins
```

期望看到 `(MUX UNCLAIMED) (GPIO UNCLAIMED)`。

## 编译与安装

在 RK3588 上执行（Debian 11 / kernel 5.10+ 已验证）：

```bash
git clone <your-repo-url> rk3588-xvc
cd rk3588-xvc
make
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now xvcserver
```

`make install` 会安装：

- `/usr/local/bin/xvcserver`
- `/etc/systemd/system/xvcserver.service`

查看状态与日志：

```bash
systemctl status xvcserver
journalctl -u xvcserver -f
```

## Vivado 使用

Tcl 方式：

```tcl
connect_hw_server
open_hw_target -xvc_url <板卡IP>:2542
```

GUI：Hardware Manager → Open Target → 选择 XVC，填写板卡 IP 和端口 `2542`。

> 注意：服务端同一时刻只服务一个客户端。Vivado 关闭 target 之前，其他客户端会排队。

## 性能与协议说明

- 默认 TCK 由启动时校准得出（通常 500~550 ns），也可由客户端通过 `settck:` 调整；比请求更快的周期会被钳位并回传实际值。
- `getinfo:` 返回 `xvcServer_v1.0:1048576`。
- JTAG 向量为 LSB-first（byte 0 的 bit 0 最先移出）。
- 信号在 TCK 低电平时建立，上升沿采样，TDO 在 TCK 低电平期间读取。

### MMIO 寄存器细节（Rockchip GPIO V2.1）

已验证的控制器版本 ID 为 `0x0101157C`。关键寄存器（相对 `GPIO3_BASE = 0xFEC40000`）：

| 偏移 | 名称 | 用途 |
|---|---|---|
| `0x00` | `SWPORT_DR_L` | 低 16 位数据，高 16 位写使能掩码 |
| `0x08` | `SWPORT_DDR_L` | 方向寄存器 |
| `0x70` | `EXT_PORT_V2` | 输入电平 |
| `0x78` | `VERSION_ID` | 版本识别 |

写输出电平示例：

```c
regs[0] = ((mask & 0xffff) << 16) | (level & mask);
```

## 测试工具

`tools/xvc_test.py` 会执行 `getinfo`、`settck`、长向量移位和 IDCODE 扫描：

```bash
python3 tools/xvc_test.py <板卡IP>
```

正常应看到类似：

```
getinfo -> xvcServer_v1.0:1048576
settck(100ns) -> actual 500 ns
IDCODE scan -> 0x13919093 (plausible)
```

`tools/xvc_burn.py` 可持续发送移位向量，方便用示波器或其他会话采样 GPIO 电平。

## 常见问题

- **`Xicom 50-38 Unable to connect to debug core(s)`**：早期版本声明最大 65536 bit，Vivado 发送 65741 bit 会被拒。当前版本已扩大到 1 Mbit，请确认 `getinfo` 返回 `...:1048576`。
- **IDCODE 全 1**：检查 TDO 是否接到了 `GPIO3_A3`（不是 A2），以及 FPGA JTAG Bank 供电。
- **速率只有 200 kHz**：说明 MMIO 快速路径未启用，检查 `/dev/mem` 权限与日志中的 `MMIO fast path enabled`。

## 安全提示

服务端默认监听 `0.0.0.0:2542`，且 JTAG 可用于烧录/调试 FPGA。建议在生产环境中用防火墙限制来源 IP，不要暴露到公网。

## 许可

MIT License，详见 [LICENSE](LICENSE)。

Copyright (c) 2026 王涛 (Wang Tao)
