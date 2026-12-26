# Debugging & Hardening Log

This document records the build, bring-up, and kernel/QEMU hardening issues resolved while developing `qemu-virtio-lab` on Apple Silicon macOS (QEMU `v9.2.0`, Linux `v6.12`, Buildroot `2025.02`).

For current verified status and planned follow-up work, see [roadmap.md](roadmap.md).

## Build & Host Bring-Up Issues

### 1. Invalid shell assignment in `config/versions.env`
- **Symptom**: Sourcing `config/versions.env` tried to execute `v9.2.0` as a command.
- **Cause**: Whitespace after `=` in `QEMU_VERSION= v9.2.0`.
- **Fix**: Removed extraneous spaces (`QEMU_VERSION=v9.2.0`, `LINUX_VERSION=v6.12`, `BUILDROOT_VERSION=2025.02`). Verified with `bash -n` and `source`.

### 2. Missing Homebrew build dependencies
- **Symptom**: `scripts/host-check.sh` reported missing QEMU, Meson, and Ninja binaries.
- **Fix**: Installed via `brew install qemu meson ninja pkg-config`. `host-check.sh` now reports `host-check: OK`.

### 3. QEMU `configure` invoked via Python
- **Symptom**: `scripts/build-qemu.sh` ran `python3 ./configure`, failing with a Python `SyntaxError`.
- **Cause**: QEMU's `configure` entry point is a shell script, not a Python script.
- **Fix**: Invoked `./configure ...` directly.

### 4. Incorrect QEMU Ninja build directory check
- **Symptom**: `build-qemu.sh` checked `build/qemu/build.ninja` and ran Ninja against the source tree instead of the out-of-tree build directory.
- **Cause**: QEMU `v9.2.0` configures an out-of-tree Meson build under `build/qemu/build/`.
- **Fix**: Switched to `ninja -C "$QEMU/build"` and `ninja -C "$QEMU/build" install`.

### 5. Missing `distlib` for QEMU `mkvenv`
- **Symptom**: QEMU configure failed with `found no usable distlib`.
- **Fix**: Installed `distlib` into Homebrew Python (`python3 -m pip install --user --break-system-packages distlib`).

### 6. macOS bundled GNU Make 3.81 too old for Linux 6.12
- **Symptom**: Kernel build rejected `/usr/bin/make` (GNU Make 3.81); Linux 6.12 requires GNU Make >= 4.0.
- **Fix**: Installed Homebrew `make` and initially pointed `MAKE` at `/opt/homebrew/opt/make/libexec/gnubin/make` (later superseded by the Docker build container in issue #11).

### 7. Missing `ld.lld` during LLVM kernel build experiment
- **Symptom**: `LLVM=1` kernel configuration could not locate `ld.lld`.
- **Fix**: Installed `brew install llvm lld` and added both bin directories to `PATH` (later superseded by the Docker build container in issue #11).

### 8. Missing `<elf.h>` for Linux host tools on macOS
- **Symptom**: Building `scripts/sorttable` and `scripts/mod/mk_elfconfig` failed because Darwin lacks Linux/glibc `<elf.h>`.
- **Fix**: Prototyped a minimal `host-compat/elf.h` injected via `HOSTCFLAGS_*`. This worked for early host tools but later exposed deeper incompatibilities in `modpost` (see issue #11), after which `host-compat/` was removed.

### 9. Missing `<byteswap.h>` in `modpost.h`
- **Symptom**: `scripts/mod/modpost.h` failed to include GNU `<byteswap.h>` on macOS.
- **Fix**: Mapped `bswap_16/32/64` to macOS `<libkern/OSByteOrder.h>` in `host-compat/byteswap.h` (removed once builds moved to Docker in issue #11).

### 10. Verified native ARM64 QEMU host binary
- **Verification**: Ran `output/qemu/bin/qemu-system-aarch64 --version` and `-machine virt,help` to confirm QEMU `9.2.0` and the ARM64 `virt` machine model were operational.

### 11. Native macOS Linux guest build failure (`modpost` headers & APFS case collisions)
- **Symptom**:
  - Linux `6.12` host tools (`scripts/mod/modpost.c`, `file2alias.c`) depend on glibc ELF relocation and UUID definitions that conflict with macOS Darwin headers (`uuid_t`, `gethostuuid()`), triggering undeclared identifier errors (`EI_MAG0`, `R_MIPS_LO16`, `ELF64_R_TYPE`).
  - Default macOS APFS is case-insensitive, causing source filename collisions (e.g., `xt_CONNMARK.h` vs. `xt_connmark.h`).
- **Fix**: Introduced `Dockerfile` (Ubuntu 24.04 ARM64 + `gcc-aarch64-linux-gnu`) and `scripts/build-guest-docker.sh`. Linux and Buildroot source/build trees live inside case-sensitive ext4 Docker volumes (`qemu-virtio-lab-build` and `qemu-virtio-lab-output`), and only the final `Image` and `rootfs.ext4` artifacts are copied back to macOS (avoiding ~13 GiB of Buildroot intermediates on the host).
- **Cleanup**: Removed `host-compat/` and local `build/linux` / `build/buildroot`; added a guard in `scripts/build-guest.sh` redirecting macOS users to `build-guest-docker.sh`.

## Device Model & Kernel Driver Hardening

### 12. QEMU assertion failure: missing `vdc->get_features` callback
- **Symptom**: Launching with `CUSTOM_DEVICE=1 ./scripts/run.sh` aborted with:
  ```text
  Assertion failed: (vdc->get_features != NULL), function virtio_bus_device_plugged, file virtio-bus.c, line 65.
  ```
- **Cause**: QEMU requires every `VirtioDeviceClass` plugged onto `virtio-bus` to implement `get_features`.
- **Fix**: Implemented `virtio_custom_get_features()` in `hw/virtio/virtio-custom.c` and assigned `vdc->get_features`.

### 13. DMA coherency & parent transport device ownership (`9867f56`)
- **Problem**: Calling `dma_alloc_coherent()` on the `virtio_device` child fails or bypasses IOMMU/DMA-mask setup because Linux attaches DMA configuration to the underlying PCI transport device.
- **Fix**: Allocated all coherent buffers against `custom->vdev->dev.parent` and exposed them to user space via `dma_mmap_coherent()` so architecture-appropriate page table attributes (`pgprot`) are enforced on ARM64.

### 14. Concurrent request races, false sharing, & timeout Use-After-Free (`9867f56`)
- **Problem**: Sharing a single request slot breaks concurrent `ioctl()` callers, and freeing a request buffer immediately on `wait_for_completion_timeout()` expiry risks a Use-After-Free if QEMU finishes the DMA descriptor later.
- **Fix**:
  - Allocated per-request `struct virtio_custom_req` contexts from a dedicated `SLAB_HWCACHE_ALIGN` `kmem_cache`, placing `____cacheline_aligned` on `cmd` and `resp` to separate DMA payloads from CPU synchronization primitives (`done`, `ref`).
  - Split submission into `virtqueue_kick_prepare()` under `spin_lock_irqsave()` and `virtqueue_notify()` outside the lock so slow MMIO doorbell exits do not keep interrupts disabled.
  - Added dual `kref` ownership (caller + device/virtqueue). On timeout, only the caller reference is dropped; the device reference is released either on late IRQ completion or during `virtio_custom_dma_cleanup()` via `virtio_reset_device()` + `virtqueue_detach_unused_buf()`.

### 15. QEMU DMA bounds validation & error status propagation (`bc97738`)
- **Problem**: Unchecked `cmd.len` and raw `cpu_physical_memory_read/write()` skipped DMA address-space checks and obscured memory transaction failures.
- **Fix**: Migrated to `dma_memory_read()` / `dma_memory_write()` over `vdev->dma_as`, enforced `0 < cmd.len <= 16 MiB` (`VIRTIO_CUSTOM_MAX_DMA_LEN`), used `g_try_malloc()` to return `VIRTIO_CUSTOM_STATUS_ENOMEM` cleanly instead of aborting QEMU, and mapped non-`MEMTX_OK` `MemTxResult` values to `VIRTIO_CUSTOM_STATUS_EIO` / `-EIO`.
