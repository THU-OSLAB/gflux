# 多 R3 启动与 ImageSeed

`../scripts/build-multi-image.sh manifest seed.elf [seed.elf ...]` 将一个或多个 Linux ELF 与实例清单打包到 `build/gflux-multi.iso`。ELF 模块的序号从 0 开始；实例数量来自清单，不等于模块数量。

例如让三个 R3 共用 worker 1：

```text
GFLUX_INSTANCES_V1
seed=0 cpus=1 mode=shared
seed=0 cpus=1 mode=shared
seed=0 cpus=1 mode=shared
```

```sh
GFLUX_INSTANCE_MEMORY=1G ./scripts/build-multi-image.sh instances.txt build/r3-image/gflux.elf
```

`GFLUX_INSTANCE_MEMORY` 声明每个 R3 的 RAM 容量，默认为 512 MiB。它不表示预先触碰这么多物理内存，也不设置一个单独的“初始内存”参数。`cpus` 是 R0 worker ID，BSP/sidecar 通常为 0，不能分配给 R3。支持 `1,3-5`。`mode=fixed` 要求实例的 CPU 分配互不重叠；`mode=shared` 允许多个实例常驻同一 worker，由该 worker 保存/恢复上下文。整个清单采用同一种模式。

可用 `pci=10,18` 显式授予 bus-0 PCI BDF（十六进制）；每个设备由一个实例拥有，重复授权会在进入 Linux 前拒绝。UART 输入属于实例 1，各实例保留输出。

## 共享与私有状态

R0 在启动探针复用低内存前创建 VM 所有的 loaded Seed。同一个 ELF 的只读 `PT_LOAD` 页共享；可写段、BSS、Linux RAM、页表、boot stack、R0 常驻上下文分别属于实例。同一文件可被任意清单记录引用；多个输入 ELF 只有在字节完全相同时才复用同一个 Seed。不同 config 的 ELF 可以同时加载，跨 config 的部分代码页去重尚未实现。

Seed 镜像 backing 按 2 MiB 对齐，适合的代码区间继续使用 PMD 大页。R3 的 `__pa()`/`__va()` 同时处理共享镜像与 Seed control page；普通 RAM/PT 页仍走基于 physical bias 的快速路径。

每个 worker 的常驻目录按实际分配数量创建。每个常驻实例有自己的 MM 活动引用、返回记录、异常/IRQ 注册、FS/GS/PKRU/XSAVE 状态和 PCID 缓存。PCID 命名空间包括一个 kernel tag 和八个 private tags；硬件 tag 不足时使用独立的共享替换缓存。R3 内核映射的 fence 只撤销所属实例的非 GLOBAL tags；R0 映射变更使用全上下文失效。

Seed control page 由受信任的 R3 kernel 使用，属于 kernel protection key。它缓存该精确 ELF 的 MPK 准入结果和 built-in RAID6 算法索引，匹配 CPU 型号、能力、XCR0 与可见的 hybrid core type。第一个实例执行完整检查/benchmark，其余实例复用结果并保留能力检查；发布失败、等待超时或签名不匹配时走原初始化路径。可加载的 RAID6 模块执行自己的算法选择。

Console 使用有界缓冲；队列满时施加 backpressure，不丢字节。sidecar 以非阻塞单字节 UART 排出穿插时钟轮询，避免 R3 启动逐字节等待 UART。长时间大量输出仍受 UART 总带宽约束。

## VM 容量与当前边界

RAM 起点按 Linux 的 256 MiB sparsemem section 对齐，以免小实例跨 section 多分配一份元数据。GPA 空洞不触碰 backing。VM 仍须提供所有实例声明地址范围对应的 E820 高内存；这轮没有实现动态 GPA frame allocator、RAM 回收或运行时 create/destroy API。R0 supervisor direct map 的当前上限为 64 GiB。

100 个每实例声明 64 MiB 的实例测试使用 32-GiB 外层 VM、2 个 vCPU。超卖测试的普通匿名 RAM backend 使用：

```text
-object memory-backend-ram,id=ram,size=32G,reserve=off
-machine q35,accel=kvm,memory-backend=ram -m 32G
```

`reserve=off` 是外层 VMM 的提交策略，不改变 R3 内存容量；不需要调整 host sysctl。virtiofs 的共享 memfd backend 是另一条部署路径。

Boot ABI 为 9，R0/R3 需要一起重建。原双 ELF 打包脚本可作为两实例示例；通用多实例部署使用新的清单脚本。
