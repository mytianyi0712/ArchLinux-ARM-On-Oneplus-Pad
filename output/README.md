# output（本地产物，gitignore）

这里放**当前版本**的最终产物，方便直接刷机/回滚。内容不进入 git：

```text
output/
├── images/
│   ├── boot-r220-larb29.img              完整 boot 镜像（A/B 通用，64 MiB）
│   ├── SILICIUM_UEFI-opd2407-r214.fd     仅 UEFI FD（2 MiB）
│   ├── Image-r206                        当前内核
│   └── arch-initramfs.cpio               内嵌 initramfs
├── dtb/opd2407-r220.dtb
└── modules/                              设备上当前部署的模块
    ├── camera/  wifi/  audio/  gpu/  bt/  display/  core/
```

## 校验

```bash
sha256sum -c output/SHA256SUMS
```

## 重新生成

- `scripts/build-kernel.sh` → `output/kernel/Image`、`output/kernel/opd2407-r220.dtb`
- `scripts/build-modules.sh` → `output/modules/*`
- `scripts/pack-boot.sh` → `output/images/boot-*.img`

## 版本

当前基线 **r220**（2026-11-28）：

```text
boot-r220-larb29.img   7c030d2e0e3aa1de19ac77e61ffc50812bc3ab5b675c640b4341cf190885c354
Image-r206             e45fc25f202df5cc085bb428d619951e6357a5fd7af95bc658a4c05a10326a34
opd2407-r220.dtb       efec29b26694b9548d7bc268342be63fea6f35da1901235cd93feb14a5f36f30
UEFI FD r214           4d2ecd02a2e3bffcb70a03b1e04ac0d6c966fe8973a9d9fec9375ab305bf3f52
```

历史镜像在仓库外的 `归档/工作区/`；发布时把需要长期保留的产物挂到 GitHub
Releases，不要塞回 git。
