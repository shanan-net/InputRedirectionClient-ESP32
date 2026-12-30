# Gamepad Adapter for 3DS

固件将 ESP32-S3 配置为 2.4 GHz Wi-Fi AP，接收单个有线 XInput（Xbox 360 风格）USB 手柄，并按 InputRedirectionClient-Qt 协议向 3DS 周期发送 UDP 输入帧。

## Wi-Fi / 3DS 连接

- SSID：`3DS-Input-Bridge`
- 密码：`3dsinput`
- AP 地址：`192.168.4.1`（DHCP 服务由 ESP-IDF SoftAP 提供）
- 无线信道：固定为 1（2.4 GHz；如当地环境干扰较大，可在代码中改为 6 或 11）
- 加密：WPA2-PSK，明确使用 AES-CCMP（不启用 WPA3 或 TKIP，优先兼容 3DS）
- Input Redirection UDP 端口：`4950`

本地连接检测模拟已经启用：DHCP 将本机作为 DNS，`conntest.nintendowifi.net` 返回 `192.168.4.1`，HTTP 端口 80 返回 `200 OK` 和 `X-Organization: Nintendo`；`nncs1/nncs2.app.nintendowifi.net` 也指向本机，并吸收 UDP 10025、33334 探测包。这依据社区对 3DS 连接测试的公开逆向记录实现。

**这只是让系统连接测试可能显示成功，不会给 AP 提供真实互联网。** Nintendo 的在线服务也不会因此恢复。3DS 上连接 AP 后，再启动 Rosalina 的 InputRedirection。Luma 将 UDP socket 绑定到 3DS 自己的 IP 地址，因此固件从 DHCP 地址分配事件取得客户端 IP，并每 50 ms 向该地址的 UDP 4950 端口单播完整 20 字节输入帧（而不是广播）。串口日志应出现 `AP DHCP 分配客户端 IP`；连接 InputRedirection 后测试按键/摇杆，现有 USB 报告日志应随手柄输入变化。

## 手柄映射

协议帧兼容 [TuxSH/InputRedirectionClient-Qt](https://github.com/TuxSH/InputRedirectionClient-Qt)：按键使用 3DS active-low 位序，左摇杆转换为 Circle Pad，右摇杆旋转 45 度后作为 C-Stick；LT/RT 分别映射为 ZL/ZR（触发值达到 128 时按下），XInput Guide 映射为 3DS HOME。触屏和 POWER 接口按键保持释放。

按键映射可在 `main/input_mapping.h` 中配置：调整 `INPUT_BUTTON_MAPPINGS` 表来改变 XInput 按键到 3DS 按键的对应关系；`INPUT_TRIGGER_THRESHOLD` 用于设置 LT/RT 的触发阈值。摇杆转换规则仍在 `main.c` 中。

目前 USB 端只识别一个直接连接的有线 XInput 接口；普通 USB HID 手柄、无线 Xbox 手柄以及 USB Hub 尚未支持。开发板需将 ESP32-S3 USB OTG 接口接成 USB Host，并为手柄提供足够的 5 V 电源。
