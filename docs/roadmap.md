# Status & Engineering Roadmap

For resolved build, bring-up, and kernel hardening issues, see [debugging-log.md](debugging-log.md).

## Current Status

There are no open blocking issues. The following end-to-end flows are implemented and verified:

- **Virtio-9P host sharing & module loading**: Mount `guest-driver/` via `host_share` inside the ARM64 guest and hot-load `virtio_custom.ko` without rebuilding the rootfs.
- **Custom Virtio-1.0 PCI DMA engine**: Booting with `CUSTOM_DEVICE=1 ./scripts/run.sh` enumerates `virtio-custom-pci` (`VIRTIO_ID_CUSTOM 43`, PCI ID `0x1af4:0x106b`), binds the modular driver, and runs the probe-time DMA self-test (`COPY`, `INVERT`).
- **Zero-copy character device & benchmark harness**: `/dev/virtio_custom` exposes per-FD `dma_alloc_coherent()` + `dma_mmap_coherent()` buffers with `VIRTIO_CUSTOM_IOC_DMA` (zero-copy) and `VIRTIO_CUSTOM_IOC_DMA_COPY` (copy-based A/B baseline), exercised by `userspace/dma_stress_test.c`.
- **Sysfs diagnostics & hardware telemetry**: `/sys/bus/virtio/devices/virtio*/dma_test` triggers on-demand self-tests and `dma_stats` reads live 64-bit device config counters (`write_count`, `dma_transfers`, `dma_bytes`) via `virtio_cread64()`.
- **Headless automated benchmark runner**: `./scripts/run-bench.py` boots QEMU over a PTY, logs in, mounts the 9P share, loads `virtio_custom.ko`, runs `-B` and multi-threaded stress tests, checks guest exit codes, and saves logs to `logs/bench-latest.log` (git-ignored).

## Engineering Backlog

1. **Hardware virtualization (`-accel hvf`) & async QEMU DMA worker**
   - Add optional `ACCEL=hvf` support (`-accel hvf -cpu host`) in `scripts/run.sh` for near-native ARM64 execution on macOS Apple Silicon (QEMU binary already carries `com.apple.security.hypervisor`).
   - Offload `virtio_custom_handle_output()` DMA work from the synchronous vCPU thread to QEMU's `thread_pool_submit_aio()` (or `IOThread` + `ioeventfd` on Linux KVM hosts) to decouple doorbell latency and fill the 128-entry virtqueue pipeline.
2. **Eliminate QEMU host bounce buffer**
   - Replace `g_try_malloc()` + `dma_memory_read/write()` with `dma_memory_set()` for `VIRTIO_CUSTOM_DMA_FILL` and chunked `dma_memory_map()` (with overlap handling) for `COPY` / `INVERT` to eliminate the extra host-side copy on large payloads.
3. **Virtio-1.0 protocol & edge-case polish**
   - Pass the actual number of bytes written to `in_sg` (0 when `elem->in_num == 0`) to `virtqueue_push()` in `hw/virtio/virtio-custom.c`.
   - Convert shared UAPI descriptors in `include/uapi_virtio_custom.h` to explicit little-endian types (`__le32` / `__le64` with QEMU `virtio_tswap*` helpers) for cross-endian Virtio-1.0 compliance.
4. **Expand automated negative test coverage**
   - Add kernel-level boundary checks covering `> 16 MiB` (`-EINVAL`) and invalid GPA (`-EIO`), plus automated `dma_stats` delta assertions inside `scripts/run-bench.py`.
