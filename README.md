# laksa-hls-kria-dirver

A generic Linux platform driver for Vitis HLS kernels that expose AXI Lite control registers and one or more `m_axi` data ports. It exposes `/dev/laksa` as a character device and lets userspace manage the full DMA lifecycle — no kernel recompilation needed when switching to a different HLS design.

Tested on Kria KV260 board, which has **ZynqMP** (Zynq UltraScale+), with linux kernel version `5.15.0-1027-xilinx-zynqmp`.

---

## How it works

```
Userspace app
    │
    │  ioctl(/dev/laksa, ...)
    ▼
laksa driver
    ├── dma_alloc_coherent  →  DMA buffer pool (up to 16 buffers)
    └── iowrite32 / ioread32  →  AXI Lite register space  →  HLS kernel (PL)
```

The driver is intentionally design-agnostic: buffer sizes, argument counts, and register offsets are all passed at runtime by the caller.

---

## Prerequisites

- Linux kernel headers for the running kernel (`/lib/modules/$(uname -r)/build`)
- A Device Tree node with `compatible = "tud,laksa"` pointing at the AXI Lite register region of your HLS IP (see [Device Tree](#device-tree))
- AXI Lite register offsets for your HLS kernel — found in the Vitis HLS synthesis report or the generated `x<kernel_name>_hw.h` header

---

## Build & Install

```bash
# Build the kernel module
make

# Install, register with depmod, and load immediately (requires root)
sudo make install

# Verify the module is loaded
lsmod | grep laksa

# Unload and remove
sudo make uninstall
```

The `install` target:
1. Copies `laksa.ko` to `/lib/modules/$(uname -r)/extra/`
2. Copies `laksa.h` to `/usr/local/include/` so userspace programs can `#include <laksa.h>` from any directory
3. Runs `depmod -a` to update module dependencies
4. Writes `/etc/modules-load.d/laksa.conf` so the module loads on every boot
5. Loads the module immediately with `modprobe`

---

## Device Tree

Add a node under your PL bus (usually `amba_pl` on ZynqMP) with:

```dts
laksa_0: laksa@a0000000 {
    compatible = "tud,laksa";
    reg = <0x0 0xa0000000 0x0 0x10000>;  /* AXI Lite base address and size */
};
```

- `reg`: the physical base address and size of the AXI Lite register window assigned to the HLS IP in Vivado's address editor.
- The driver maps this region with `ioremap` and uses it for all `iowrite32`/`ioread32` calls.

For ZynqMP the address is typically in the `0xa000_0000`–`0xbfff_ffff` range (HP0–HP3 slave ports). Confirm the exact address in Vivado → Address Editor.

---

## Loading on Kria KV260 (Bitstream + Device Tree Overlay)

On Kria, the PL bitstream and its device tree node are applied dynamically at runtime via `fpgautil` — no base device tree edit or reboot needed.

### 1. Write the overlay source

```dts
/dts-v1/;
/plugin/;

/ {
    fragment@0 {
        target-path = "/";
        __overlay__ {
            #address-cells = <2>;
            #size-cells = <2>;

            hls_kernel: hls_kernel@a0000000 {
                compatible = "tud,laksa";
                reg = <0x0 0xa0000000 0x0 0x10000>;
            };
        };
    };
};
```

Use the AXI Lite base address and size from Vivado's Address Editor (see [Device Tree](#device-tree)). Save it as e.g. `hls_kernel.dts`.

### 2. Compile it to a `.dtbo`

```bash
dtc hls_kernel.dtbo -o hls_kernel.dtsi
```

### 3. Reset the PL, load the bitstream and overlay

```bash
sudo fpgautil -R                   # reset the PL / remove any currently loaded overlay
sudo fpgautil -b design.bit.bin    # load the Vivado-generated bitstream
sudo fpgautil -o hls_kernel.dtbo   # apply the overlay — probes the driver, creates /dev/laksa
```

### 4. Run your userspace program

```bash
sudo ./run_hls
```

If `/dev/laksa` doesn't appear after step 3, check `dmesg` for probe errors (see [Debugging](#debugging)).

---

## Finding Register Offsets

Vitis HLS generates a hardware header alongside the bitstream. Look for:

```
<project>/solution1/impl/ip/drivers/<kernel>/src/x<kernel>_hw.h
```

It contains `#define` macros like:

```c
#define X<KERNEL>_CONTROL_ADDR_AP_CTRL   0x00
#define X<KERNEL>_CONTROL_ADDR_A_DATA    0x10
#define X<KERNEL>_CONTROL_ADDR_A_DATAHI  0x14
#define X<KERNEL>_CONTROL_ADDR_B_DATA    0x1c
#define X<KERNEL>_CONTROL_ADDR_B_DATAHI  0x20
#define X<KERNEL>_CONTROL_ADDR_C_DATA    0x28
#define X<KERNEL>_CONTROL_ADDR_C_DATAHI  0x2c
```

Each `m_axi` argument has a low word (`_DATA`) and a high word (`_DATAHI`) register for the 64-bit physical address. The `AP_CTRL` offset is the control register — almost always `0x00`.

These offsets are passed directly to `IOCTL_START_KERNEL` at runtime.

---

## IOCTL API

Include `laksa.h` in your userspace application. Open `/dev/laksa` and use the following ioctls. All calls are serialised internally by a mutex — the device supports only one concurrent user.

### `IOCTL_ALLOC_BUFFER`

Allocate a DMA-coherent buffer. The driver assigns a buffer index (slot 0–15) used as a handle in all subsequent calls.

```c
struct hls_alloc alloc = { .size = N_BYTES };
ioctl(fd, IOCTL_ALLOC_BUFFER, &alloc);
// alloc.idx is now the handle
```

Up to **16 buffers** (`HLS_MAX_BUFS`) can be live at once.

### `IOCTL_FREE_BUFFER`

Release a previously allocated buffer.

```c
__u32 idx = alloc.idx;
ioctl(fd, IOCTL_FREE_BUFFER, &idx);
```

The driver will free any buffers still alive on module removal.

### `IOCTL_WRITE_BUFFER`

Copy data from userspace into a DMA buffer.

```c
struct hls_transfer xfer = {
    .idx  = alloc.idx,
    .data = (__u64)(uintptr_t)my_data_ptr,
    .size = N_BYTES,
};
ioctl(fd, IOCTL_WRITE_BUFFER, &xfer);
```

### `IOCTL_READ_BUFFER`

Copy data from a DMA buffer back to userspace.

```c
struct hls_transfer xfer = {
    .idx  = result_idx,
    .data = (__u64)(uintptr_t)output_ptr,
    .size = N_BYTES,
};
ioctl(fd, IOCTL_READ_BUFFER, &xfer);
```

### `IOCTL_START_KERNEL`

Write each argument's physical address into its AXI Lite register pair, then assert `ap_start`.

```c
struct hls_start start = {
    .ctrl_offset = 0x00,   /* ap_ctrl register offset — almost always 0x00 */
    .num_args    = 3,
    .args = {
        /* arg 0: buffer A → AXI Lite registers at offsets 0x10 / 0x14 */
        { .buf_idx = buf_a, .low_offset = 0x10, .high_offset = 0x14 },
        /* arg 1: buffer B → 0x1c / 0x20 */
        { .buf_idx = buf_b, .low_offset = 0x1c, .high_offset = 0x20 },
        /* arg 2: buffer C (output) → 0x28 / 0x2c */
        { .buf_idx = buf_c, .low_offset = 0x28, .high_offset = 0x2c },
    },
};
ioctl(fd, IOCTL_START_KERNEL, &start);
```

Up to **16 arguments** (`HLS_MAX_ARGS`) per launch.

### `IOCTL_POLL_DONE`

Read the `ap_done` bit from the control register. Returns `1` when the kernel has finished, `0` while it is still running.

```c
int done = 0;
while (!done)
    ioctl(fd, IOCTL_POLL_DONE, &done);
```

---

## Complete Userspace Example

```c
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <laksa.h>

/* Register offsets from x<kernel>_hw.h */
#define CTRL   0x00
#define A_LO   0x10
#define A_HI   0x14
#define B_LO   0x1c
#define B_HI   0x20
#define C_LO   0x28
#define C_HI   0x2c

#define N 1024

#define DEVICE_FILE "/dev/laksa"

int main(void)
{
    int fd = open(DEVICE_FILE, O_RDWR);

    /* 1. Allocate buffers */
    struct hls_alloc a = { .size = N * sizeof(float) };
    struct hls_alloc b = { .size = N * sizeof(float) };
    struct hls_alloc c = { .size = N * sizeof(float) };
    ioctl(fd, IOCTL_ALLOC_BUFFER, &a);
    ioctl(fd, IOCTL_ALLOC_BUFFER, &b);
    ioctl(fd, IOCTL_ALLOC_BUFFER, &c);

    /* 2. Prepare and write input data */
    float src_a[N], src_b[N];
    for (int i = 0; i < N; i++) { src_a[i] = i; src_b[i] = i * 2.0f; }

    struct hls_transfer wa = { .idx = a.idx, .data = (uint64_t)src_a, .size = sizeof(src_a) };
    struct hls_transfer wb = { .idx = b.idx, .data = (uint64_t)src_b, .size = sizeof(src_b) };
    ioctl(fd, IOCTL_WRITE_BUFFER, &wa);
    ioctl(fd, IOCTL_WRITE_BUFFER, &wb);

    /* 3. Launch kernel */
    struct hls_start start = {
        .ctrl_offset = CTRL,
        .num_args    = 3,
        .args = {
            { .buf_idx = a.idx, .low_offset = A_LO, .high_offset = A_HI },
            { .buf_idx = b.idx, .low_offset = B_LO, .high_offset = B_HI },
            { .buf_idx = c.idx, .low_offset = C_LO, .high_offset = C_HI },
        },
    };
    ioctl(fd, IOCTL_START_KERNEL, &start);

    /* 4. Poll for completion */
    int done = 0;
    while (!done)
        ioctl(fd, IOCTL_POLL_DONE, &done);

    /* 5. Read results */
    float result[N];
    struct hls_transfer rc = { .idx = c.idx, .data = (uint64_t)result, .size = sizeof(result) };
    ioctl(fd, IOCTL_READ_BUFFER, &rc);

    /* 6. Free buffers */
    __u32 idxs[] = { a.idx, b.idx, c.idx };
    for (int i = 0; i < 3; i++)
        ioctl(fd, IOCTL_FREE_BUFFER, &idxs[i]);

    close(fd);
    printf("result[0] = %f\n", result[0]);
    return 0;
}
```

Compile with:

```bash
gcc run_hls.c -o run_hls
```

---

## Compile-time Constants

These limits are defined in [laksa.h](laksa.h) and must match between the kernel module and any userspace code that uses `struct hls_start`.

| Macro          | Default | Description                                      |
|----------------|---------|--------------------------------------------------|
| `HLS_MAX_BUFS` | 16      | Maximum number of simultaneously allocated DMA buffers |
| `HLS_MAX_ARGS` | 16      | Maximum number of `m_axi` arguments per kernel launch |

If your HLS design requires more, increase both values, recompile the module, and reinstall.

---

## Debugging

```bash
# Watch driver log messages in real time
sudo dmesg -w | grep laksa

# Check the character device node
ls -l /dev/laksa

# Confirm the module is loaded
modinfo laksa
```
