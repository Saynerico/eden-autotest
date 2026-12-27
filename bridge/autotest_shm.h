// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <type_traits>

#include <nlohmann/json.hpp>

#include "common/common_types.h"

namespace Autotest {

// ABI v1 binary layout for zero-copy IPC frame reading (Windows CreateFileMapping / POSIX shm_open).
// All integers are little-endian. Header and slot payloads are 64-byte aligned.
inline constexpr u8 ShmMagic[8] = {'E', 'D', 'N', 'S', 'H', 'M', '0', '1'};
inline constexpr u32 ShmVersion = 1;
inline constexpr u32 ShmSlotCount = 3; // Triple-buffered ring (lock-free, tear-free via seqlock)
inline constexpr u32 ShmPixelFormatBgra8 = 1;
inline constexpr u32 ShmFlagActive = 1u << 0;

struct ShmHeader {
    u8 magic[8];      // Offset  0: "EDNSHM01"
    u32 version;      // Offset  8: 1
    u32 header_size;  // Offset 12: 64
    u32 slot_count;   // Offset 16: 3
    u32 slot_stride;  // Offset 20: 64 + align_up(width * height * 4, 64)
    u32 width;        // Offset 24: frame width in pixels
    u32 height;       // Offset 28: frame height in pixels
    u32 pixel_format; // Offset 32: 1 = BGRA8 (B,G,R,A top-to-bottom, no row padding)
    u32 flags;        // Offset 36: bit 0 = active (1 while streaming, 0 on clean stop)
    u64 publish_seq;  // Offset 40: monotonically increasing published frame count (atomic release)
    u32 latest_slot;  // Offset 48: index [0..slot_count-1] of newest completed slot (atomic release)
    u32 writer_pid;   // Offset 52: OS PID of eden-autotest.exe
    u64 reserved;     // Offset 56: 0
};
static_assert(sizeof(ShmHeader) == 64);
static_assert(std::is_standard_layout_v<ShmHeader>);

struct ShmSlotHeader {
    u64 seq;          // Offset  0: seqlock (odd = write in progress, even = complete frame)
    u64 frame_index;  // Offset  8: Eden Vulkan compositor frame counter
    u64 timestamp_us; // Offset 16: steady_clock microseconds when captured
    u32 width;        // Offset 24: frame width in pixels
    u32 height;       // Offset 28: frame height in pixels
    u32 stride_bytes; // Offset 32: width * 4
    u32 byte_size;    // Offset 36: width * height * 4
    u32 pixel_format; // Offset 40: 1 = BGRA8
    u32 reserved0;    // Offset 44: 0
    u64 reserved1;    // Offset 48: 0
    u64 reserved2;    // Offset 56: 0
};
static_assert(sizeof(ShmSlotHeader) == 64);
static_assert(std::is_standard_layout_v<ShmSlotHeader>);

/// Lock-free triple-buffered shared-memory latest-frame exporter for low-latency local consumers.
class SharedFrameBuffer {
public:
    struct Config {
        std::string name; // e.g. "Local\\eden-autotest-frame-27770"
        u32 width{640};
        u32 height{360};
    };

    SharedFrameBuffer();
    ~SharedFrameBuffer();

    SharedFrameBuffer(const SharedFrameBuffer&) = delete;
    SharedFrameBuffer& operator=(const SharedFrameBuffer&) = delete;

    bool IsActive() const;
    u32 Width() const;
    u32 Height() const;
    std::string Name() const;

    bool Start(const Config& cfg, std::string& error_out);
    void PushFrame(const u8* bgra, u32 src_w, u32 src_h, u64 frame_idx, u64 ts_us);
    nlohmann::json Status() const;
    nlohmann::json Stop();

private:
    void CloseMappingLocked();

    mutable std::mutex write_mutex;
    std::atomic<bool> active{false};

    Config config;
    u32 slot_stride{0};
    u32 pixel_bytes{0};
    std::size_t total_bytes{0};
    u32 next_slot{0};
    u32 writer_pid{0};

    std::atomic<u64> frames_published{0};
    std::atomic<u64> last_frame_index{0};
    std::atomic<u64> last_timestamp_us{0};

    u8* base_ptr{nullptr};
    void* map_handle{nullptr}; // HANDLE on Windows
    int posix_fd{-1};          // shm_open fd on POSIX
};

} // namespace Autotest
