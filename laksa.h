// SPDX-License-Identifier: GPL-2.0-only
/*
 * laksa.h - Shared UAPI header for the HLS m_axi kernel driver.
 *
 * Include this file in both the kernel module and userspace applications.
 * All buffer sizes, argument counts, and register offsets are determined
 * at runtime by the caller — nothing is hardcoded for a specific HLS design.
 */

#ifndef LAKSA_H
#define LAKSA_H

#ifdef __KERNEL__
#    include <linux/ioctl.h>
#    include <linux/types.h>
#else
#    include <stdint.h>
#    include <sys/ioctl.h>
typedef uint32_t __u32;
typedef uint64_t __u64;
#endif

/* Maximum number of DMA buffers the driver can manage simultaneously */
#define HLS_MAX_BUFS 16

/* Maximum number of m_axi arguments a single kernel invocation can have */
#define HLS_MAX_ARGS 16

/*
 * struct hls_alloc - Request allocation of one DMA-coherent buffer.
 *
 * Userspace fills in @size, then passes the struct to IOCTL_ALLOC_BUFFER.
 * The driver fills in @idx, which is the handle used in all subsequent calls.
 */
struct hls_alloc {
    __u64 size; /* in:  requested size in bytes                  */
    __u32 idx;  /* out: buffer index assigned by the driver (0-based) */
    __u32 _pad; /* padding for alignment                         */
};

/*
 * struct hls_transfer - Describe a data transfer to or from a buffer.
 *
 * Used by both IOCTL_WRITE_BUFFER and IOCTL_READ_BUFFER.
 *   WRITE: copies @size bytes FROM userspace @data INTO buf[@idx]
 *   READ:  copies @size bytes FROM buf[@idx]  INTO userspace @data
 *
 * @size must be <= the size the buffer was allocated with.
 */
struct hls_transfer {
    __u32 idx; /* buffer index returned by IOCTL_ALLOC_BUFFER   */
    __u32 _pad;
    __u64 data; /* userspace virtual address of the data buffer  */
    __u64 size; /* number of bytes to transfer                   */
};

/*
 * struct hls_arg - Map one DMA buffer to one AXI Lite argument register pair.
 *
 * The driver writes the physical address of buf[@buf_idx] into the two
 * AXI Lite registers at @low_offset (bits [31:0]) and @high_offset (bits
 * [63:32]).
 *
 * The correct offsets come from the Vitis HLS synthesis report or the
 * generated header (e.g. xmain_top_hw.h).
 */
struct hls_arg {
    __u32 buf_idx;     /* index of the DMA buffer to pass as this argument */
    __u32 low_offset;  /* AXI Lite register offset for address bits [31:0]  */
    __u32 high_offset; /* AXI Lite register offset for address bits [63:32] */
    __u32 _pad;
};

/*
 * struct hls_start - Full description of one kernel launch.
 *
 * @ctrl_offset: byte offset of the ap_ctrl register in the AXI Lite space.
 *              For Vitis HLS this is almost always 0x00.
 * @num_args:   number of valid entries in @args[].
 * @args:       argument-to-buffer mappings, one per m_axi port.
 */
struct hls_start {
    __u32 ctrl_offset;
    __u32 num_args;
    struct hls_arg args[HLS_MAX_ARGS];
};

/* ioctl magic number */
#define HLS_MAGIC          'H'

/*
 * IOCTL_ALLOC_BUFFER  - Allocate a DMA-coherent buffer.
 *                       arg: pointer to struct hls_alloc (in/out)
 *
 * IOCTL_FREE_BUFFER   - Release a previously allocated buffer.
 *                       arg: pointer to __u32 holding the buffer index
 *
 * IOCTL_WRITE_BUFFER  - Copy data from userspace into a buffer.
 *                       arg: pointer to struct hls_transfer
 *
 * IOCTL_READ_BUFFER   - Copy data from a buffer into userspace.
 *                       arg: pointer to struct hls_transfer
 *
 * IOCTL_START_KERNEL  - Write argument addresses to AXI Lite registers
 *                       and assert ap_start.
 *                       arg: pointer to struct hls_start
 *
 * IOCTL_POLL_DONE     - Read ap_done bit from the control register.
 *                       arg: pointer to int (0 = still running, 1 = done)
 */
#define IOCTL_ALLOC_BUFFER _IOWR(HLS_MAGIC, 0, struct hls_alloc)
#define IOCTL_FREE_BUFFER  _IOW(HLS_MAGIC, 1, __u32)
#define IOCTL_WRITE_BUFFER _IOW(HLS_MAGIC, 2, struct hls_transfer)
#define IOCTL_READ_BUFFER  _IOW(HLS_MAGIC, 3, struct hls_transfer)
#define IOCTL_START_KERNEL _IOW(HLS_MAGIC, 4, struct hls_start)
#define IOCTL_POLL_DONE    _IOR(HLS_MAGIC, 5, int)

#endif /* LAKSA_H */
