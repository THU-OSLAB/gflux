# gFlux hostfs：单实例目录共享与 OCI rootfs

状态：按 2026-09-22 更新后的 goal 实施；本目录是 gFlux 专属 hostfs 设计和实现的位置。
本文是当前单实例实施摘要；完整设计依据为工作区外层的
`/home/oslab/flux-gr3/host-filesystem-design.md`，其中的安全、缓存、生命周期和验收约束仍适用。
目前尚未接通设备和挂载，不把本设计或已有 Linux 驱动源码当作运行成功。

## 目标与参考

单个 VM → gflux-r0 → 一个 gflux-r3 Linux → 应用。支持通用 OCI bundle 的 rootfs 和
bind mounts，使应用通过 R3 Linux VFS 访问授权的宿主目录，能够加载动态 `/bin/bash`
和其他程序；不针对固定 bundle 路径编写特例。

原 Flux 参考仓库只读：`oslab-ar200ca-225h:~/flux-sosp26-ae/flux`，本次核对提交
`8ffa052e4a2cd43070078d98e49169432714ef35`。重点参考
`flux/runc/config.c` 的 bundle/root.path/readonly 解析与
`flux/runc/rootfs.c` 的 rootfs、挂载顺序、进入容器根目录语义。
保留行为，不移植旧 `flux_hostfs` 的宿主 libc 文件调用。

## 代码归属

- `arch/gflux/hostfs/`：本设计、gFlux 专属目录导出/挂载衔接、guest 启动支持与定向测试。
- `arch/gflux/drivers/`：可共用的 PCI/MMIO/IRQ/DMA 平台胶合；控制台 hvc 也在这里。
- Linux `drivers/virtio/`、`fs/fuse/`、VFS：原样复用，不能复制或直接加入 gFlux 特例。
- `gflux-r0`：授权设备资源和地址范围、中断路由、必要硬件操作；不处理文件路径、inode 或 FUSE 请求。
- `gflux-env`：通用 VM/后端进程监督和配置入口，调用本目录约定的 hostfs 配置；不实现第二套文件服务。

平台代码优先全部在 arch 内完成。确实需要通用 Linux 改动，先证明现有接口不足并讨论，
不得先直接修改再包装为 patch。获准的必要差异按原 Flux 的有序、可校验/可回滚补丁管理。

## 数据路径

授权宿主目录 → virtiofsd → vhost-user-fs/virtio-pci → R3 virtio-fs/FUSE → R3 VFS → 应用。

使用既有 Linux virtio-pci、virtio_ring 和 virtio-fs 前端。正常文件访问不经过 R0 文件 RPC，
页缓存命中也不进入宿主。R0 只提供设备配置、受控 MMIO/中断和资源生命周期所需机制。
QEMU、KVM 和文件后端属于受信任宿主基础设施；不把此方案宣传为防御恶意宿主后端。

队列、描述符、设备控制数据使用 Flux key；应用 payload 按正常映射权限管理。
Shared key 不表示“DMA 共享”。DMA 使用实际 GPA，缓冲区持有引用到完成或确认 reset；
禁止使用 R0 私有页、页表储备或未授权页。硬件完成经既有软件通知路径进入 Linux IRQ。
普通队列提交/回收在 R3，不逐页调用 R0 注册服务。

## 导出与挂载

导出必须来自显式 bundle/root.path 或 mount source 授权，不默认暴露 `/`、home、宿主
`/proc` 或 Docker socket。路径解析、符号链接和权限不能使授权范围扩大。
每项配置包含稳定标识/tag、授权路径、ro/rw、用途和缓存策略。
只读同时落实在后端和 guest 挂载；virtiofsd 保留 sandbox/seccomp，不靠关闭保护运行。

用最小 initramfs 建立 R3 和设备，然后在 R3 内挂载 rootfs/附加文件系统、进入进程根目录，
应用 OCI argv/env/cwd/身份并执行目标。OCI JSON 不进入通用 Linux 内核源码。
挂载失败、后端退出、权限或不支持的参数返回明确错误，不静默改用宿主执行或空 rootfs。

不可变发布树可以作为执行文件/动态库来源；可变共享目录不能仅凭 cache=never 宣称
同时解决任意宿主修改、mmap 和 exec 一致性。按原 Flux 的正式运行库约束处理 PT_INTERP
和库查找，不用系统 libc/musl 替换既定 Flux runtime，也不特制静态 bash 规避动态装载。
执行内容仍需 R3 rewrite/MPK 准入，后端不得直接覆盖已验证 RX 页。

## 当前范围与验收

当前不实现多 instance、核心分配、lease、cede/regrant；它们不是 hostfs 或 bash 的前置条件。
EROFS/OverlayFS、持久 upper、DAX 和多队列优化保留为后续存储需求，不阻塞基本目录共享。

先验证真实设备通路和挂载，再运行通用 bundle。验收至少包含：

1. 目录遍历、open/read/write、stat、权限、符号/硬链接、rename/unlink、truncate 和 fsync。
2. rootfs 与 bind mount 的 ro/rw、目标路径/顺序、拒绝越界授权和挂载失败清理。
3. mmap、文件缺页、动态库/程序加载、fork/exec；MPK 开启，不恢复 host signal/alias repair。
4. `/bin/bash`、普通外部命令、cwd/env、管道、信号与进程退出；终端由 arch TTY 路径验收。
5. 225H 固定 CPU 下的原 Flux 对照和相关 LTP；失败与未实现项不能计作通过。
6. 后端故障、队列压力、阻塞唤醒、reset 后 DMA/页引用回收；不以轮询成功掩盖挂起任务。

记录请求/字节、通知、R0 gate、TLB/IPI 和慢路径成本，区分缓存命中与实际 I/O。
仅启动 virtiofsd、打包 initramfs、挂空目录或跑固定测试 ELF 都不构成功能完成。
