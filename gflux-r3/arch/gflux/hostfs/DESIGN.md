# gFlux hostfs：单实例目录共享与 OCI rootfs

状态：按 2026-09-22 更新后的 goal 实施；本目录是 gFlux 专属 hostfs 设计和实现的位置。
本文是当前单实例实施摘要；完整设计依据为工作区外层的
`/home/oslab/flux-gr3/host-filesystem-design.md`，其中的安全、缓存、生命周期和验收约束仍适用。
设备、真实文件 I/O、正常 reset/rebind 及正式后端监督已接通并在 225H 验证；
通用 OCI 配置/guest 启动与动态 bash 尚待完成，不把单项 I/O 回归当作完整验收。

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

### env 导出清单 v1

`gflux-env run-r0 ... --hostfs exports.json --virtiofsd /path/to/virtiofsd`
直接监督后端与 VM，不需要额外 QEMU 包装器。清单中的相对 source 以清单目录为基准：

```json
{
  "version": 1,
  "backend_cpu": 0,
  "exports": [
    { "tag": "workspace", "source": "./workspace", "read_only": false, "cache": "mutable", "epoch": 1 },
    { "tag": "runtime", "source": "./published-runtime", "cache": "immutable" }
  ]
}
```

- 未写 read_only 时为 true，未写 cache 时为 mutable，epoch 默认为 1；未知字段、重复 tag、
  超限设备数、immutable+rw 和 QEMU 属性注入字符均拒绝。当前 UID/GID 是显式报告的 identity
  映射；不声称支持未实现的 idmap。每次 run-r0 是独立 owner，设备和 epoch 不跨 VM 复用。
- mutable 使用 cache=never；exclusive 使用 cache=auto，调用者承诺 VM 独占写；immutable
  使用 cache=always，调用者承诺发布树不原地变化。缓存类别不是宿主文件不可变性的证明，
  guest mount/nodev/nosuid/exec 策略仍由启动层落实。
- 用 O_PATH 固定授权目录 inode，open_tree 克隆非递归 detached mount，再用 move_mount
  装入子进程的 private mount namespace；不隐式导出嵌套 host mount。
  readonly 在该 mount 上强制设置，独立于 guest 的 mount 标志；后端仍启用 namespace
  sandbox 和 seccomp kill。当前要求 root（具备 CAP_SYS_ADMIN）、宿主 Linux >= 5.2。
  依据：[open_tree](https://man7.org/linux/man-pages/man2/open_tree.2.html)、
  [move_mount](https://man7.org/linux/man-pages/man2/move_mount.2.html)。
- 私有运行目录为 0700，socket 不用于探测连接；只等待 socket 节点出现并检查后端存活。
  后端异常退出时先停止并回收 QEMU，再停止其余后端；这是一种 fail-stop 策略，不是假装
  guest drain/reset 成功，也不是失联后继续运行或在线重连。正常 TERM 同样清理进程和 socket；
  私有日志保留诊断。父进程死亡信号关闭进程失管窗口。
- 固定 vCPU CPU 集合时要求 backend_cpu 单独指定且不与之重叠；后端和 QEMU emulator/I/O
  线程使用该 CPU，vCPU 在 QMP cont 前逐一绑定。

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
