# QEMU Virtio-PCI Custom DMA Engine & Zero-Copy Linux Driver

A full-stack **ARM64 virtualization and Linux kernel systems lab** implementing a custom **Virtio-1.0 PCI DMA offload engine** (`VIRTIO_ID_CUSTOM 43`, PCI ID `0x1af4:0x106b`) in **QEMU `v9.2.0`**, a modular **Linux `v6.12` kernel driver** with zero-copy `mmap()` + `ioctl()` support, a multi-threaded **user-space benchmark suite**, and a reproducible Dockerized build pipeline on Apple Silicon macOS.

> **Highlights:** Up to **2.19x higher throughput (2,498 MiB/s vs. 1,141 MiB/s)**, **2.32x lower p50 latency**, and **4.3x lower guest CPU time** at 1 MiB payloads compared with traditional `copy_from_user()` / `copy_to_user()` I/O — verified across **8,342 hardware DMA transfers (228,434,034 bytes)** with **0 errors**.

---

## End-to-End Architecture

Control-plane commands (`28-byte` DMA descriptor) and data-plane payloads are strictly separated. Payload memory is allocated once as cache-coherent Guest Physical RAM and mapped simultaneously into **Guest Userspace (EL0)**, **Guest Kernel (EL1)**, and **QEMU's DMA AddressSpace (`vdev->dma_as`)** — eliminating user↔kernel payload copies completely.

```mermaid
flowchart TB
    subgraph EL0["Guest Userspace (ARM64 EL0)"]
        APP["dma_stress_test / Benchmark Suite"]
        UVA["User Virtual Address (mmap MAP_SHARED)"]
        IOC["ioctl(VIRTIO_CUSTOM_IOC_DMA): 40B offset request"]
    end

    subgraph EL1["Guest Linux Kernel v6.12 (ARM64 EL1)"]
        CHR["virtio_custom_chrdev.c (/dev/virtio_custom)"]
        DMA["virtio_custom_dma.c (kmem_cache, kref, spin_lock_irqsave)"]
        SYS["virtio_custom_sysfs.c (dma_test, dma_stats)"]
        VQ["Virtqueue Split Ring (virtio_pci transport)"]
    end

    subgraph RAM["Shared Coherent Guest Physical RAM"]
        BUF["DMA-Coherent Buffer (src / dst) — Zero Payload Copy"]
    end

    subgraph HOST["Host QEMU v9.2.0 (macOS Apple Silicon)"]
        VPCI["virtio-custom-pci (0x1af4:0x106b, MSI-X, BARs)"]
        VDEV["virtio-custom-device (dma_memory_read/write, VMState v2)"]
        GIC["GICv3 ITS (MSI-X interrupt routing)"]
    end

    APP -->|"direct read/write"| UVA
    APP -->|"offsets + opcode + len"| IOC
    IOC --> CHR
    CHR -->|"dma_alloc_coherent + dma_mmap_coherent"| BUF
    UVA -.->|"Page table mapping (zero-copy)"| BUF
    CHR -->|"dma_base + offset"| DMA
    DMA -->|"sg_init_one (28B cmd / 8B resp)"| VQ
    VQ -->|"MMIO notify doorbell"| VPCI
    VPCI --> VDEV
    VDEV <-->|"vdev->dma_as (GPA direct DMA)"| BUF
    VDEV -->|"virtqueue_push + virtio_notify"| GIC
    GIC -->|"MSI-X completion IRQ"| DMA
    SYS -->|"virtio_cread64 MMIO config BAR"| VPCI
```

---

## Core Engineering Features

- **Custom Virtio-1.0 PCI Hardware Model (QEMU `v9.2.0`)**: Implements `virtio-custom-device` and `virtio-custom-pci` (`patches/0001-virtio-custom-device.patch`) with a 128-entry virtqueue, 2 MSI-X vectors, `ioeventfd` property support, bounded GPA DMA operations (`COPY`, `FILL`, `INVERT`, 16 MiB limit), `MemTxResult` error-status mapping, and `VMStateDescription` (v2) live-migration fields.
- **Single-Source-of-Truth UAPI / ABI**: [`include/uapi_virtio_custom.h`](include/uapi_virtio_custom.h) defines the binary contract shared across Host QEMU (via symlink), Guest Kernel, and User Space (`VIRTIO_ID_CUSTOM`, opcodes, status codes, DMA descriptors, device config registers, and `ioctl` commands).
- **Zero-Copy Character Device (`/dev/virtio_custom`)**: Per-FD `dma_alloc_coherent()` + `dma_mmap_coherent()` buffers expose physically contiguous, cache-coherent DMA memory directly to EL0. `VIRTIO_CUSTOM_IOC_DMA` passes only byte offsets with overflow-safe bounds checks; `VIRTIO_CUSTOM_IOC_DMA_COPY` provides a `copy_from_user()` / `copy_to_user()` baseline using reusable per-FD coherent bounce buffers for apples-to-apples benchmarking.
- **Concurrency & Memory-Safety Hardening**: Modular driver (`virtio_custom_main.c`, `virtio_custom_dma.c`, `virtio_custom_chrdev.c`, `virtio_custom_sysfs.c`) using a `SLAB_HWCACHE_ALIGN` `kmem_cache`, `____cacheline_aligned` protocol payloads, split-kick submission (`virtqueue_kick_prepare()` under `spin_lock_irqsave()`, `virtqueue_notify()` outside the lock), and dual `kref` ownership with `virtqueue_detach_unused_buf()` on teardown to prevent timeout Use-After-Free (UAF) races.
- **Observability & Self-Verification**: Probe-time DMA self-test plus sysfs interfaces for on-demand testing (`/sys/bus/virtio/devices/virtio*/dma_test`) and live 64-bit hardware config counters (`dma_stats` via `virtio_cread64()`).

---

## Benchmarks & Verification

**Testbed**: QEMU `v9.2.0` (`-machine virt,gic-version=3 -cpu max -smp 2 -m 512M`, TCG) on Apple Silicon macOS | Guest: Linux `6.12.0` aarch64 SMP PREEMPT (Buildroot `2025.02`, 465 MiB usable RAM) | Tool: `/mnt/dma_stress_test` (`-O2 -pthread -static`).

### Zero-Copy (`mmap`) vs. Copy-Based (`copy_from_user` / `copy_to_user`)

Measured with `/mnt/dma_stress_test -B` (`VIRTIO_CUSTOM_DMA_COPY`, 5 warm-up iterations excluded per mode, exact `memcmp` verification after each run).

| Payload | Iters | Zero-Copy Throughput | ZC p50 / p99 | ZC Guest CPU | Copy-Based Throughput | CP p50 / p99 | CP Guest CPU | Speedup |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **4 KiB** | 200 | 12.38 MiB/s | 301.0 / 476.0 us | **0.5 ms** | 12.34 MiB/s | 303.0 / 495.0 us | 5.6 ms | 1.00x |
| **64 KiB** | 200 | **175.35 MiB/s** | 328.0 / 491.0 us | **19.4 ms** | 148.48 MiB/s | 422.0 / 498.0 us | 28.3 ms | **1.18x** |
| **256 KiB** | 100 | **668.36 MiB/s** | 387.0 / 519.0 us | **10.8 ms** | 494.67 MiB/s | 502.0 / 570.0 us | 22.7 ms | **1.35x** |
| **1 MiB** | 50 | **2,498.25 MiB/s** | **374.0 / 521.0 us** | **6.8 ms** | 1,141.47 MiB/s | 866.0 / 970.0 us | 29.2 ms | **2.19x** |

**Key Takeaways**:
- At **4 KiB**, throughput is dominated by fixed synchronous TCG MMIO doorbell + IRQ latency (~300 us per op), so both modes deliver ~12.4 MiB/s — yet Zero-Copy already reduces guest CPU time by **11.2x** (`0.5 ms` vs. `5.6 ms`).
- As payload grows, user↔kernel copy overhead scales linearly while Zero-Copy stays nearly flat in latency (`p50` grows only `301 -> 374 us` from 4 KiB to 1 MiB, vs. `303 -> 866 us` for Copy-Based), reaching **2.19x throughput** and **4.29x lower guest CPU time** at 1 MiB.
- Absolute small-packet IOPS is bounded by QEMU TCG's synchronous vCPU-thread trap execution on macOS; enabling `-accel hvf` / Linux KVM `ioeventfd` + `IOThread` is tracked in [`docs/roadmap.md`](docs/roadmap.md).

### Multi-Threaded Concurrency Stress Test

Each iteration executes `FILL -> COPY -> INVERT` on disjoint slices of mmap'd coherent DMA RAM and verifies every byte in user space. Negative sanity checks (`len=0`, OOB offset, invalid opcode -> `EINVAL`) run automatically before every stress test.

| Command | Mode | Ops | Bytes Transferred | Wall Time | Throughput | Errors |
|---|---|---:|---:|---:|---:|---:|
| `/mnt/dma_stress_test -t 8 -i 100 -s 4096` | 8 threads, per-thread FD | 2,400 | 9.38 MiB | 0.383 s | 6,273.0 ops/s (24.50 MiB/s) | **0** |
| `/mnt/dma_stress_test -t 16 -i 100 -s 4096 -S` | 16 threads, shared FD | 4,800 | 18.75 MiB | 0.645 s | 7,439.7 ops/s (29.06 MiB/s) | **0** |

**Hardware Counter Reconciliation** (`cat /sys/bus/virtio/devices/virtio*/dma_stats`):
After probe self-test (`2` ops / `114 B`), the full A/B benchmark sweep (`1,140` ops / `198,942,720 B` including warm-ups), and both stress tests (`7,200` ops / `29,491,200 B`), QEMU's MMIO config space reported an exact match: `dma_transfers: 8342`, `dma_bytes: 228434034`.

---

## Engineering Highlights & Challenges Solved

1. **Resolving macOS Darwin `modpost` & APFS Case-Sensitivity Conflicts**
   Native Linux `6.12` guest builds failed on macOS because kernel host tools (`scripts/mod/modpost.c`, `file2alias.c`) depend on glibc ELF/UUID definitions that conflict with Darwin headers (`uuid_t`, `gethostuuid()`), and default case-insensitive APFS collides on filenames like `xt_CONNMARK.h` vs. `xt_connmark.h`. Architected an Ubuntu 24.04 ARM64 Docker build pipeline storing source and build trees inside case-sensitive ext4 Docker volumes and exporting only `Image` and `rootfs.ext4` (~110 MiB total instead of ~13 GiB of intermediates).

2. **ARM64 DMA Cache Coherency & Parent Transport Ownership**
   In the Linux Virtio bus model, DMA masks and IOMMU configuration live on the underlying PCI transport device rather than the child `virtio_device`. Allocating coherent buffers against `custom->vdev->dev.parent` and mapping them via `dma_mmap_coherent()` ensures architecture-appropriate page-table attributes (`pgprot`) on ARM64, preventing stale cache reads between EL0, EL1, and QEMU DMA accesses.

3. **Lock-Minimized Virtqueue Submission & Timeout Use-After-Free Prevention**
   Because virtqueues are not thread-safe and share ring metadata with the MSI-X completion IRQ handler, concurrent submission uses a `SLAB_HWCACHE_ALIGN` `kmem_cache`, `____cacheline_aligned` `cmd`/`resp` fields (preventing false sharing), and split-kick submission (`virtqueue_kick_prepare()` inside `spin_lock_irqsave()`, `virtqueue_notify()` outside so slow MMIO exits never hold IRQs disabled). Dual `kref` ownership (caller + device) guarantees timed-out requests stay valid until late completion or `virtio_reset_device()` + `virtqueue_detach_unused_buf()` on teardown.

Deep-dive documentation:
- [`docs/virtio-data-flow.md`](docs/virtio-data-flow.md) — End-to-end Virtio ring, MMIO, MSI-X, and debugging cheat sheet (QEMU monitor & `-trace` events)
- [`docs/debugging-log.md`](docs/debugging-log.md) — Full log of 15 build, bring-up, and kernel/QEMU hardening fixes
- [`docs/roadmap.md`](docs/roadmap.md) — Current status and next steps (`-accel hvf`, async `thread_pool_submit_aio`, `dma_memory_map`)

---

## Repository Layout

| Path | Purpose |
|---|---|
| `include/uapi_virtio_custom.h` | Shared binary ABI/UAPI header across QEMU, Linux kernel driver, and user space |
| `patches/` | QEMU `v9.2.0` patch (`0001-virtio-custom-device.patch`) and device model notes |
| `guest-driver/` | Modular Linux `v6.12` driver (`main`, `dma`, `chrdev`, `sysfs`) and Makefile |
| `userspace/` | Multi-threaded stress test and Zero-Copy vs. Copy-Based A/B benchmark (`dma_stress_test.c`) |
| `scripts/` | Build, host-check, source-fetch, Docker driver build, QEMU boot, and headless benchmark (`run-bench.py`) scripts |
| `config/` | Pinned versions (`versions.env`), kernel config fragment, and Buildroot fragment |
| `docs/` | Data-flow cheat sheet, debugging/hardening log, and engineering roadmap |
| `Dockerfile` | Ubuntu 24.04 ARM64 cross-compilation container definition |
| `build/qemu/` | QEMU source and out-of-tree Meson/Ninja build tree (macOS, untracked) |
| `output/` | Installed `qemu-system-aarch64`, guest `Image`, and `rootfs.ext4` (untracked) |

---

## Quick Start

Versions are pinned in `config/versions.env` (QEMU `v9.2.0`, Linux `v6.12`, Buildroot `2025.02`).
Requires Apple Silicon macOS, Homebrew (`brew install qemu meson ninja pkg-config`), and Docker Desktop (for Linux/driver builds only).

```sh
# 1. Check host tools, fetch pinned sources, and build QEMU natively on macOS
./scripts/host-check.sh
./scripts/fetch-sources.sh
./scripts/build-qemu.sh

# 2. Apply the custom Virtio-PCI DMA device patch to QEMU
cd build/qemu && git apply ../../patches/0001-virtio-custom-device.patch && ninja -C build install && cd ../..

# 3. Build guest kernel/rootfs and out-of-tree driver + user-space benchmark in Docker
./scripts/build-guest-docker.sh
./scripts/build-driver-docker.sh

# 4. Run benchmarks & stress tests automatically (headless PTY runner)
./scripts/run-bench.py

# Or boot interactively with custom Virtio-PCI device and Virtio-9P host sharing
CUSTOM_DEVICE=1 ./scripts/run.sh
```

`./scripts/run-bench.py` boots QEMU, logs in as `root`, mounts the 9P share, loads `virtio_custom.ko`, runs `-B` plus both stress tests, verifies exit codes, and writes the full serial transcript to `logs/bench-latest.log` (git-ignored). Supports `--bench-only`, `--stress-only`, `--log PATH`, and `--no-log`.

For interactive debugging, log in as `root` (empty password) and quit QEMU with `Ctrl-a`, release, then `x`.

```sh
# Inside the guest
mkdir -p /mnt && mount -t 9p -o trans=virtio host_share /mnt
insmod /mnt/virtio_custom.ko

# Inspect hardware self-test and live 64-bit DMA telemetry counters
cat /sys/bus/virtio/devices/virtio*/dma_test
cat /sys/bus/virtio/devices/virtio*/dma_stats

# Run benchmarks & concurrency stress tests
/mnt/dma_stress_test -B
/mnt/dma_stress_test -t 8 -i 100 -s 4096
/mnt/dma_stress_test -t 16 -i 100 -s 4096 -S
```

<details>
<summary>Docker Volume Layout & Rebuild Notes</summary>

`build-guest-docker.sh` runs inside an Ubuntu 24.04 ARM64 container (`Dockerfile`) to avoid macOS Darwin header conflicts and APFS case collisions:

| Location | Contents |
|---|---|
| Docker volume `qemu-virtio-lab-build` | Linux and Buildroot sources and build trees (case-sensitive ext4) |
| Docker volume `qemu-virtio-lab-output` | Full guest output including Buildroot intermediates |
| `output/guest/` on macOS | `Image` and `rootfs.ext4`, copied out after build |

- Delete `.docker-sources-ready` to force a fresh source fetch inside the Docker volume.
- `run.sh` only reads artifacts under `output/`, so Docker Desktop does not need to stay running to boot the guest.
- Rebuild the guest only when modifying `config/linux-aarch64.config` or `config/buildroot-aarch64.fragment`; driver and user-space changes rebuild quickly via `./scripts/build-driver-docker.sh`.

</details>

---

## License

This project is licensed under the GNU General Public License v2.0 — see [LICENSE](LICENSE) for details.
