# userspace

设备侧的应用和工具，不依赖 Android。

## stylus/

OnePlus Pencil 的 BLE 应用：

```text
stylus/
├── oplus-pen-daemon.py       BLE 配对、电量、侧键 -> uinput
├── oplus-pen-config.py       GTK4 配置界面
├── extension/                GNOME Shell 顶栏扩展（历史，KDE 下不用）
├── modules/                  daemon 的 Python 模块
├── systemd/                  user service
├── default-config.json
└── install.sh
```

安装：

```bash
./userspace/stylus/install.sh
```

侧键默认映射为 `KEY_F21`，由 daemon 转成组合键；配置写在用户目录。
GNOME 扩展是早期桌面环境的遗留，KDE 下只保留 daemon 和 GTK 配置 GUI。

## tools/

| 文件 | 用途 |
|---|---|
| `opdterm2.py` | 主机侧串口控制台（经 systemd-run 脱离 user namespace） |
| `chk_size.py` | 设备侧按 mtree 校验 pacman 包文件大小 |
| `chk_elf.py` | 检查 ELF/库是否被截断 |
| `usb-watch.sh` | 主机侧 USB 枚举/掉线观察 |

这些工具只读或只做诊断，不写分区。刷机/写寄存器的脚本不放这里。
