// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "autotest_shm.h"

#include <algorithm>
#include <cstring>

#include "common/logging.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "common/string_util.h"
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Autotest {

namespace {

constexpr u32 AlignUp64(u32 v) {
    return (v + 63u) & ~63u;
}

void CopyOrResampleBgra(const u8* src, u32 src_w, u32 src_h, u8* dst, u32 dst_w, u32 dst_h) {
    if (src_w == dst_w && src_h == dst_h) {
        std::memcpy(dst, src, static_cast<std::size_t>(dst_w) * dst_h * 4);
        return;
    }

    // Fast exact 2x2 box average (e.g. 1280x720 recording -> 640x360 SHM)
    if (src_w == dst_w * 2 && src_h == dst_h * 2) {
        const std::size_t src_row_bytes = static_cast<std::size_t>(src_w) * 4;
        for (u32 y = 0; y < dst_h; ++y) {
            const u8* r0 = src + static_cast<std::size_t>(y * 2) * src_row_bytes;
            const u8* r1 = r0 + src_row_bytes;
            u8* out = dst + static_cast<std::size_t>(y) * dst_w * 4;
            for (u32 x = 0; x < dst_w; ++x) {
                const std::size_t sx = static_cast<std::size_t>(x) * 8;
                const std::size_t dx = static_cast<std::size_t>(x) * 4;
                for (std::size_t c = 0; c < 4; ++c) {
                    const u32 sum = static_cast<u32>(r0[sx + c]) +
                                    static_cast<u32>(r0[sx + 4 + c]) +
                                    static_cast<u32>(r1[sx + c]) +
                                    static_cast<u32>(r1[sx + 4 + c]);
                    out[dx + c] = static_cast<u8>((sum + 2u) >> 2);
                }
            }
        }
        return;
    }

    // General nearest-neighbor fallback for arbitrary paired resolutions
    for (u32 y = 0; y < dst_h; ++y) {
        const u32 sy = static_cast<u32>((static_cast<u64>(y) * src_h) / dst_h);
        const u8* src_row = src + static_cast<std::size_t>(sy) * src_w * 4;
        u8* dst_row = dst + static_cast<std::size_t>(y) * dst_w * 4;
        for (u32 x = 0; x < dst_w; ++x) {
            const u32 sx = static_cast<u32>((static_cast<u64>(x) * src_w) / dst_w);
            std::memcpy(dst_row + static_cast<std::size_t>(x) * 4,
                        src_row + static_cast<std::size_t>(sx) * 4, 4);
        }
    }
}

std::string NormalizeShmName(const std::string& raw_name) {
    std::string out = raw_name;
#ifdef _WIN32
    if (out.rfind("Local\\", 0) != 0 && out.rfind("Global\\", 0) != 0) {
        out = "Local\\" + out;
    }
#else
    if (out.empty() || out.front() != '/') {
        out = "/" + out;
    }
#endif
    return out;
}

} // namespace

SharedFrameBuffer::SharedFrameBuffer() = default;

SharedFrameBuffer::~SharedFrameBuffer() {
    Stop();
}

bool SharedFrameBuffer::IsActive() const {
    return active.load(std::memory_order_acquire);
}

u32 SharedFrameBuffer::Width() const {
    std::scoped_lock lk{write_mutex};
    return config.width;
}

u32 SharedFrameBuffer::Height() const {
    std::scoped_lock lk{write_mutex};
    return config.height;
}

std::string SharedFrameBuffer::Name() const {
    std::scoped_lock lk{write_mutex};
    return config.name;
}

bool SharedFrameBuffer::Start(const Config& cfg, std::string& error_out) {
    std::scoped_lock lk{write_mutex};
    if (active.load(std::memory_order_acquire)) {
        error_out = "Shared frame buffer already active (call /shm/stop first)";
        return false;
    }
    if (cfg.name.empty() || cfg.name.size() > 200) {
        error_out = "Invalid shared memory name";
        return false;
    }

    config = cfg;
    config.width = std::clamp<u32>(cfg.width, 64, 3840);
    config.height = std::clamp<u32>(cfg.height, 64, 2160);
    config.name = NormalizeShmName(cfg.name);

    pixel_bytes = config.width * config.height * 4;
    slot_stride = static_cast<u32>(sizeof(ShmSlotHeader)) + AlignUp64(pixel_bytes);
    total_bytes = sizeof(ShmHeader) + static_cast<std::size_t>(ShmSlotCount) * slot_stride;
    next_slot = 0;

#ifdef _WIN32
    writer_pid = static_cast<u32>(GetCurrentProcessId());
    const std::wstring wname = Common::UTF8ToUTF16W(config.name);
    const DWORD size_high = static_cast<DWORD>((static_cast<u64>(total_bytes) >> 32) & 0xFFFFFFFFULL);
    const DWORD size_low = static_cast<DWORD>(static_cast<u64>(total_bytes) & 0xFFFFFFFFULL);

    HANDLE hmap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, size_high,
                                     size_low, wname.c_str());
    if (!hmap) {
        error_out = "CreateFileMappingW failed (error " + std::to_string(GetLastError()) + ")";
        return false;
    }

    void* view = MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0, 0, total_bytes);
    if (!view) {
        const DWORD err = GetLastError();
        CloseHandle(hmap);
        error_out = "MapViewOfFile failed (error " + std::to_string(err) + ")";
        return false;
    }

    map_handle = static_cast<void*>(hmap);
    base_ptr = static_cast<u8*>(view);
#else
    writer_pid = static_cast<u32>(getpid());
    int fd = shm_open(config.name.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        error_out = "shm_open failed";
        return false;
    }
    if (ftruncate(fd, static_cast<off_t>(total_bytes)) != 0) {
        close(fd);
        shm_unlink(config.name.c_str());
        error_out = "ftruncate failed";
        return false;
    }
    void* view = mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) {
        close(fd);
        shm_unlink(config.name.c_str());
        error_out = "mmap failed";
        return false;
    }
    posix_fd = fd;
    base_ptr = static_cast<u8*>(view);
#endif

    std::memset(base_ptr, 0, total_bytes);

    auto* hdr = reinterpret_cast<ShmHeader*>(base_ptr);
    std::memcpy(hdr->magic, ShmMagic, sizeof(ShmMagic));
    hdr->version = ShmVersion;
    hdr->header_size = static_cast<u32>(sizeof(ShmHeader));
    hdr->slot_count = ShmSlotCount;
    hdr->slot_stride = slot_stride;
    hdr->width = config.width;
    hdr->height = config.height;
    hdr->pixel_format = ShmPixelFormatBgra8;
    hdr->publish_seq = 0;
    hdr->latest_slot = 0;
    hdr->writer_pid = writer_pid;
    hdr->reserved = 0;

    std::atomic_ref<u32>(hdr->flags).store(ShmFlagActive, std::memory_order_release);

    frames_published.store(0, std::memory_order_relaxed);
    last_frame_index.store(0, std::memory_order_relaxed);
    last_timestamp_us.store(0, std::memory_order_relaxed);
    active.store(true, std::memory_order_release);

    LOG_INFO(Frontend, "Autotest SHM started: {} ({}x{}, {} bytes, {} slots)", config.name,
             config.width, config.height, total_bytes, ShmSlotCount);
    return true;
}

void SharedFrameBuffer::PushFrame(const u8* bgra, u32 src_w, u32 src_h, u64 frame_idx, u64 ts_us) {
    if (!active.load(std::memory_order_acquire) || !bgra || src_w == 0 || src_h == 0) {
        return;
    }

    std::scoped_lock lk{write_mutex};
    if (!active.load(std::memory_order_relaxed) || !base_ptr) {
        return;
    }

    const u32 slot_idx = next_slot;
    next_slot = (next_slot + 1u) % ShmSlotCount;

    u8* slot_base = base_ptr + sizeof(ShmHeader) + static_cast<std::size_t>(slot_idx) * slot_stride;
    auto* slot_hdr = reinterpret_cast<ShmSlotHeader*>(slot_base);
    u8* slot_pixels = slot_base + sizeof(ShmSlotHeader);

    std::atomic_ref<u64> seq_ref(slot_hdr->seq);
    const u64 prev_seq = seq_ref.load(std::memory_order_relaxed);

    // Begin seqlock write (odd = write in progress)
    seq_ref.store(prev_seq + 1u, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    slot_hdr->frame_index = frame_idx;
    slot_hdr->timestamp_us = ts_us;
    slot_hdr->width = config.width;
    slot_hdr->height = config.height;
    slot_hdr->stride_bytes = config.width * 4;
    slot_hdr->byte_size = pixel_bytes;
    slot_hdr->pixel_format = ShmPixelFormatBgra8;
    slot_hdr->reserved0 = 0;
    slot_hdr->reserved1 = 0;
    slot_hdr->reserved2 = 0;

    CopyOrResampleBgra(bgra, src_w, src_h, slot_pixels, config.width, config.height);

    // End seqlock write (even = complete & tear-free)
    seq_ref.store(prev_seq + 2u, std::memory_order_release);

    auto* hdr = reinterpret_cast<ShmHeader*>(base_ptr);
    std::atomic_ref<u32>(hdr->latest_slot).store(slot_idx, std::memory_order_release);
    const u64 pub = frames_published.fetch_add(1u, std::memory_order_relaxed) + 1u;
    std::atomic_ref<u64>(hdr->publish_seq).store(pub, std::memory_order_release);

    last_frame_index.store(frame_idx, std::memory_order_relaxed);
    last_timestamp_us.store(ts_us, std::memory_order_relaxed);
}

nlohmann::json SharedFrameBuffer::Status() const {
    std::scoped_lock lk{write_mutex};
    return nlohmann::json{
        {"ok", true},
        {"active", active.load(std::memory_order_acquire)},
        {"name", config.name},
        {"total_bytes", total_bytes},
        {"header_size", sizeof(ShmHeader)},
        {"slot_header_size", sizeof(ShmSlotHeader)},
        {"slot_count", ShmSlotCount},
        {"slot_stride", slot_stride},
        {"width", config.width},
        {"height", config.height},
        {"pixel_format", "bgra8"},
        {"pixel_format_id", ShmPixelFormatBgra8},
        {"writer_pid", writer_pid},
        {"frames_published", frames_published.load(std::memory_order_relaxed)},
        {"last_frame_index", last_frame_index.load(std::memory_order_relaxed)},
        {"last_timestamp_us", last_timestamp_us.load(std::memory_order_relaxed)},
    };
}

void SharedFrameBuffer::CloseMappingLocked() {
    if (base_ptr) {
        auto* hdr = reinterpret_cast<ShmHeader*>(base_ptr);
        std::atomic_ref<u32>(hdr->flags).store(0u, std::memory_order_release);
#ifdef _WIN32
        UnmapViewOfFile(base_ptr);
#else
        munmap(base_ptr, total_bytes);
#endif
        base_ptr = nullptr;
    }
#ifdef _WIN32
    if (map_handle) {
        CloseHandle(static_cast<HANDLE>(map_handle));
        map_handle = nullptr;
    }
#else
    if (posix_fd >= 0) {
        close(posix_fd);
        posix_fd = -1;
        if (!config.name.empty()) {
            shm_unlink(config.name.c_str());
        }
    }
#endif
}

nlohmann::json SharedFrameBuffer::Stop() {
    nlohmann::json summary;
    {
        std::scoped_lock lk{write_mutex};
        const bool was_active = active.exchange(false, std::memory_order_acq_rel);
        CloseMappingLocked();
        summary = nlohmann::json{
            {"ok", true},
            {"active", false},
            {"was_active", was_active},
            {"name", config.name},
            {"frames_published", frames_published.load(std::memory_order_relaxed)},
            {"last_frame_index", last_frame_index.load(std::memory_order_relaxed)},
            {"last_timestamp_us", last_timestamp_us.load(std::memory_order_relaxed)},
        };
        if (was_active) {
            LOG_INFO(Frontend, "Autotest SHM stopped: {} ({} frames published)", config.name,
                     frames_published.load(std::memory_order_relaxed));
        }
    }
    return summary;
}

} // namespace Autotest
