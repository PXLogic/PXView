/*
 * This file is part of the PXView project.
 * PXView is based on DSView.
 * PXView is based on PulseView.
 *
 * Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
 * Copyright (C) 2013 DreamSourceLab <support@dreamsourcelab.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
 */

// One-way dependency: this TU may include logicsnapshot.h; logicsnapshot.h
// must NOT include this header (would be circular). LogicSnapshot holds the
// writer via unique_ptr<forward-declared type> and forwarders in the .cpp.

#include <algorithm>
#include <chrono>
#include <thread>

#include "pv/base/pxvdef.h"
#include "pv/base/log.h"
#include "pv/core/thread_naming.h"
#include "pv/base/perf.h"   // PXV_PERF_COPY_* (registry macros)
#include "pv/data/snapshot/logicsnapshot.h"
#include "pv/data/snapshot/logicsnapshot_diskcache_writer.h"

using namespace std;

// ----------------------------------------------------------------------------
// Construction / destruction
// ----------------------------------------------------------------------------

LogicSnapshotDiskCacheWriter::LogicSnapshotDiskCacheWriter(pv::data::LogicSnapshot *owner)
    : _owner(owner)
    , _async_running(false)
    , _async_bytes_written(0)
    , _async_write_speed_mbps(0.0)
    , _async_queue_depth(0)
    , _async_queue_bytes_size(0)
{
}

LogicSnapshotDiskCacheWriter::~LogicSnapshotDiskCacheWriter()
{
    drain_and_join();
}

// ----------------------------------------------------------------------------
// Configuration & lifecycle
// ----------------------------------------------------------------------------

void LogicSnapshotDiskCacheWriter::set_disk_cache_config(const pv::data::DiskCacheConfig &config)
{
    pxv_info("LogicSnapshotDiskCacheWriter::set_disk_cache_config: enabled=%d, path=%s",
             config.enabled, config.cache_path.c_str());
    _disk_cache_config = config;
}

bool LogicSnapshotDiskCacheWriter::is_disk_cache_active() const
{
    // _mmap_alloc stays on LogicSnapshot (cluster A) — access via back-pointer.
    return _owner->_mmap_alloc && _disk_cache_config.enabled;
}

void LogicSnapshotDiskCacheWriter::start()
{
    if (!_async_running) {
        _async_running = true;
        _async_bytes_written = 0;
        _async_thread = std::thread(&LogicSnapshotDiskCacheWriter::async_write_worker, this);
    }
}

void LogicSnapshotDiskCacheWriter::drain_and_join()
{
    // CRITICAL (Task 1): stop the async writer and drain its queue BEFORE
    // free_data() resets the mmap allocator. Otherwise the async worker could
    // still be calling allocate_block()/_mmap_alloc->get_block_data() against
    // an allocator we are about to destroy, causing a use-after-free / crash.
    if (_async_running) {
        _async_running = false;
        _async_cv.notify_all();        // wake worker so it observes !_async_running
        _async_drain_cv.notify_all();  // unblock any feed thread waiting on backpressure
        if (_async_thread.joinable()) {
            _async_thread.join();
        }
    }
    {
        std::lock_guard<std::mutex> q_lock(_async_mutex);
        // P2: 逐项归还槽位再清空（swap 到局部队列会丢掉槽位指针 → 池永久泄漏）。
        while (!_async_queue.empty()) {
            if (_async_queue.front().slot != nullptr)
                _slot_pool.release(_async_queue.front().slot);
            _async_queue.pop();
        }
        _async_queue_depth = 0;
        _async_queue_bytes_size = 0;
        // worker 已 join、队列已空 → 无在飞槽位，可安全释放整个池。
        _slot_pool.reset();
        _async_drain_cv.notify_all();  // final release for any straggler feed thread
    }
}

// ----------------------------------------------------------------------------
// Stats
// ----------------------------------------------------------------------------

double LogicSnapshotDiskCacheWriter::get_disk_write_speed_mbps() const
{
    return _async_write_speed_mbps.load();
}

size_t LogicSnapshotDiskCacheWriter::get_disk_write_queue_depth() const
{
    return _async_queue_depth.load();
}

uint64_t LogicSnapshotDiskCacheWriter::get_disk_total_blocks_written() const
{
    // LeafBlockSpace is a private static const on LogicSnapshot — friend access.
    return _async_bytes_written.load() / pv::data::LogicSnapshot::LeafBlockSpace;
}

uint64_t LogicSnapshotDiskCacheWriter::get_async_queue_bytes() const
{
    return _async_queue_bytes_size.load();
}

// ----------------------------------------------------------------------------
// P2 槽位池（调用方必须持有 _async_mutex）
// ----------------------------------------------------------------------------

void LogicSnapshotDiskCacheWriter::SlotPool::configure(uint64_t slot_bytes,
                                                       uint32_t max_slots)
{
    // 仅在无在飞槽位时重配置，避免把已借出的指针留在旧尺寸的假设下。
    if (_in_use != 0) return;
    _storage.clear();
    _free.clear();
    _in_use = 0;
    _peak_in_use = 0;
    _slot_bytes = slot_bytes;
    _max_slots = max_slots;
}

void LogicSnapshotDiskCacheWriter::SlotPool::reset()
{
    if (_in_use != 0) return;  // 有在飞槽位时不释放（调用方应先 drain）
    _storage.clear();
    _free.clear();
    _peak_in_use = 0;
    _slot_bytes = 0;
    _max_slots = 0;
}

uint8_t *LogicSnapshotDiskCacheWriter::SlotPool::acquire()
{
    if (!configured()) return nullptr;

    if (!_free.empty()) {
        uint8_t *p = _free.back();
        _free.pop_back();
        ++_in_use;
        if (_in_use > _peak_in_use) _peak_in_use = _in_use;
        return p;
    }

    // 懒增长：只在真正需要时分配，稳态下只保留"实际并发在飞数"个槽位，
    // 而不是一上来就吃掉 slot_bytes * max_slots 的常驻内存。
    if (_storage.size() < static_cast<size_t>(_max_slots)) {
        _storage.emplace_back(std::make_unique<uint8_t[]>(static_cast<size_t>(_slot_bytes)));
        ++_in_use;
        if (_in_use > _peak_in_use) _peak_in_use = _in_use;
        return _storage.back().get();
    }

    return nullptr;  // 池耗尽 → 调用方反压等待
}

void LogicSnapshotDiskCacheWriter::SlotPool::release(uint8_t *slot)
{
    if (slot == nullptr) return;
    _free.push_back(slot);
    if (_in_use > 0) --_in_use;
}

// ----------------------------------------------------------------------------
// Enqueue (called by LogicSnapshot::append_payload)
// ----------------------------------------------------------------------------

void LogicSnapshotDiskCacheWriter::enqueue(const uint8_t *data, uint64_t length,
                                            int format, uint16_t block_bytes,
                                            uint16_t unitsize)
{
    if (length == 0) return;

    AsyncPayload payload;
    payload.length = length;
    payload.format = format;
    payload.block_bytes = block_bytes;
    payload.unitsize = unitsize;

    std::unique_lock<std::mutex> lock(_async_mutex);

    // 懒配置：首个 payload 决定槽位尺寸（上取整到 4KB）。驱动 payload 尺寸稳定，
    // 因此后续 payload 都命中池化路径。
    if (!_slot_pool.configured()) {
        const uint64_t rounded = (length + 4095ULL) & ~4095ULL;
        _slot_pool.configure(rounded, P2_MAX_SLOTS);
        pxv_info("P2 slot pool: slot_bytes=%llu max_slots=%u (upper bound %llu MB)",
                 (unsigned long long)rounded, static_cast<unsigned>(P2_MAX_SLOTS),
                 (unsigned long long)(rounded * P2_MAX_SLOTS / (1024ULL * 1024)));
    }

    const bool fits = (length <= _slot_pool.slot_bytes());
    if (fits) {
        // ---- 池化路径：取槽位 + memcpy（无堆分配、无归还 OS）----
        uint8_t *slot = nullptr;
        for (;;) {
            slot = _slot_pool.acquire();
            if (slot != nullptr) break;
            if (!_async_running.load()) {
                // 停止路径：队列即将被清空，此处 push 会变成引用已释放状态的孤儿项。
                pxv_warn("append_payload: async writer stopped while waiting for a "
                         "free slot, dropping %llu bytes", (unsigned long long)length);
                return;
            }
            // 池耗尽 → 反压：等 worker 归还槽位（它每处理完一个 payload 都会
            // 归还并 notify_one）。上界等价于 max_slots 个在飞 payload。
            _async_drain_cv.wait_for(lock, std::chrono::milliseconds(50));
        }
        std::copy_n(data, static_cast<size_t>(length), slot);
        PXV_PERF_COPY_STAGING(length);
        payload.slot = slot;
    } else {
        // ---- 超长 payload 兜底：与改造前的堆分配行为一致，保证不比现状更差 ----
        payload.heap.assign(data, data + length);
        PXV_PERF_COPY_STAGING(length);
    }

    _async_queue.push(std::move(payload));
    _async_queue_depth = _async_queue.size();
    _async_queue_bytes_size += length;

    lock.unlock();
    _async_cv.notify_one();
}

// ----------------------------------------------------------------------------
// mmap slot state
// ----------------------------------------------------------------------------

bool LogicSnapshotDiskCacheWriter::is_mmap_slot_fresh(uint16_t channel, uint64_t global_block_seq) const
{
    if (_mmap_slot_written.empty()) return false;
    // _max_blocks_per_channel stays on LogicSnapshot (cluster A) — friend access.
    uint64_t abs_slot = static_cast<uint64_t>(channel) * _owner->_max_blocks_per_channel
                      + (global_block_seq % _owner->_max_blocks_per_channel);
    if (abs_slot >= _mmap_slot_written.size()) return false;
    return !_mmap_slot_written[abs_slot];
}

void LogicSnapshotDiskCacheWriter::mark_mmap_slot_written(uint16_t channel, uint64_t global_block_seq)
{
    if (_mmap_slot_written.empty()) return;
    uint64_t abs_slot = static_cast<uint64_t>(channel) * _owner->_max_blocks_per_channel
                      + (global_block_seq % _owner->_max_blocks_per_channel);
    if (abs_slot >= _mmap_slot_written.size()) return;
    _mmap_slot_written[abs_slot] = true;
}

void LogicSnapshotDiskCacheWriter::clear_mmap_slot_written(uint16_t channel, uint64_t global_block_seq)
{
    if (_mmap_slot_written.empty()) return;
    uint64_t abs_slot = static_cast<uint64_t>(channel) * _owner->_max_blocks_per_channel
                      + (global_block_seq % _owner->_max_blocks_per_channel);
    if (abs_slot >= _mmap_slot_written.size()) return;
    _mmap_slot_written[abs_slot] = false;
}

void LogicSnapshotDiskCacheWriter::clear_mmap_slot_by_abs(uint64_t abs_slot)
{
    if (_mmap_slot_written.empty()) return;
    if (abs_slot >= _mmap_slot_written.size()) return;
    _mmap_slot_written[abs_slot] = false;
}

void LogicSnapshotDiskCacheWriter::setup_mmap_slots(size_t count)
{
    _mmap_slot_written.assign(count, false);
}

void LogicSnapshotDiskCacheWriter::clear_all_mmap_slots()
{
    _mmap_slot_written.clear();
}

// ----------------------------------------------------------------------------
// capture_ended drain (poll + timeout + force-stop)
// ----------------------------------------------------------------------------

void LogicSnapshotDiskCacheWriter::drain_queue_for_capture_end()
{
    // CRITICAL FIX: Drain the async write queue BEFORE acquiring _mutex.
    // Without this, _ring_sample_count may be stale (the async writer hasn't
    // finished writing all pending data), and the memset below would zero out
    // valid data that was still waiting in the queue.
    // We must NOT hold _mutex while waiting, because the async worker needs
    // _mutex to call append_payload_impl().
    int drain_loops = 0;
    while (true) {
        {
            std::lock_guard<std::mutex> lock(_async_mutex);
            if (_async_queue.empty() && !_async_busy.load()) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        drain_loops++;
        if (drain_loops > 10000) {  // 10s safety timeout
            pxv_err("capture_ended: async queue drain timeout!");
            // Task 5: the async worker is stuck (e.g., disk stalled) and the
            // queue is not draining. If we leave _async_running true and proceed,
            // the subsequent first_payload()/re-capture races the still-running
            // worker against the new mmap allocator. Force-stop the worker and
            // drop the residual queue so capture_ended can complete safely.
            // first_payload's `if (!_async_running)` restart will spin a fresh
            // worker on the next capture.
            _async_running = false;
            _async_cv.notify_one();        // wake worker so it exits its wait_for
            _async_drain_cv.notify_all();  // unblock any feed thread in backpressure wait
            if (_async_thread.joinable()) {
                _async_thread.join();
            }
            size_t dropped = 0;
            {
                std::lock_guard<std::mutex> q_lock(_async_mutex);
                while (!_async_queue.empty()) {
                    dropped += _async_queue.front().length;
                    if (_async_queue.front().slot != nullptr)
                        _slot_pool.release(_async_queue.front().slot);
                    _async_queue.pop();
                }
                _async_queue_depth = 0;
                _async_queue_bytes_size = 0;
                _slot_pool.reset();  // worker 已 join、队列已空
                _async_drain_cv.notify_all();  // final release for any straggler feed thread
            }
            pxv_warn("capture_ended: dropped %llu bytes from async queue after timeout",
                     (unsigned long long)dropped);
            break;
        }
    }
    if (drain_loops > 0) {
        pxv_info("capture_ended: drained async queue in %d ms", drain_loops);
    }
}

// ----------------------------------------------------------------------------
// Async writer thread function
// ----------------------------------------------------------------------------

void LogicSnapshotDiskCacheWriter::async_write_worker()
{
    pv::core::set_current_thread_name("pxv-diskcache");
    while (_async_running) {
        AsyncPayload payload;
        {
            std::unique_lock<std::mutex> lock(_async_mutex);
            _async_cv.wait_for(lock, std::chrono::milliseconds(10), [this] {
                return !_async_running || !_async_queue.empty();
            });

            if (!_async_running && _async_queue.empty()) break;
            if (_async_queue.empty()) continue;

            payload = std::move(_async_queue.front());
            _async_queue.pop();
            _async_queue_depth = _async_queue.size();
            _async_queue_bytes_size -= payload.length;
            // Publish "this payload is in flight" INSIDE the critical section,
            // atomically with the pop. A concurrent drain_queue_for_capture_end()
            // decides with `_async_queue.empty() && !_async_busy`, so the pop and
            // this flag must become visible together: setting it after the unlock
            // leaves a window where the queue is already empty and the flag is
            // still false, and the drain then returns while this payload is still
            // unwritten. capture_ended() then finalizes from a stale
            // _ring_sample_count (its tail mipmap + _sample_count are computed
            // from it), so the last chunk of the capture is silently unaccounted.
            // Empirical: with the store after the unlock this reproduced under
            // CPU contention (test_decode_chunk_alignment, 5/160 runs) with the
            // dump sequence pop -> drain-break -> busy1 -> append-enter.
            _async_busy.store(true);
            // 注意：槽位归还与 _async_drain_cv 的通知放在 payload 处理完之后
            // （见本函数尾部）—— 提前归还会让 feed 线程在 worker 还在读该槽位时
            // 就把它 memcpy 覆盖掉。
        }

        sr_datafeed_logic logic;
        logic.length = payload.length;
        logic.data = payload.data();
        logic.format = payload.format;
        // CROSS 交织块宽度必须随队列一起带过来：worker 是重新构造
        // sr_datafeed_logic，不显式赋值就会把栈垃圾传给接收端。
        logic.block_bytes = payload.block_bytes;

        // LA_CROSS_DATA: raw channel-block — forward to append_cross_payload
        //   (v1.49 bit-copy algorithm, no deinterleave).
        // LA_SPLIT_DATA (default): sample-interleaved — forward to
        //   append_payload_impl which deinterleaves into the chunk tree.
        // unitsize is only used by the SPLIT path; CROSS ignores it.
        if (logic.format == LA_CROSS_DATA) {
            // Cross data length must be a multiple of (channel_num *
            // block_bytes) bytes (each channel gets `block_bytes` per
            // interleave block). Truncate incomplete blocks to prevent
            // channel desync.
            const uint64_t per_ch = (logic.block_bytes >= 8) ? logic.block_bytes : 8;
            uint64_t chunk_size = static_cast<uint64_t>(_owner->_channel_num) * per_ch;
            if (chunk_size > 0)
                logic.length -= logic.length % chunk_size;
            // unitsize unused for CROSS path; set to 1 to avoid div-by-zero.
            logic.unitsize = 1;
        } else {
            // Sample-interleaved: unitsize = BYTES PER SAMPLE as the device
            // actually sends them, which is NOT derivable from the number of
            // ENABLED channels.
            //
            // ROOT-CAUSE FIX (v1.6.8 "samples read back as 0x55" /
            // "glitch filter finds millions of 1-sample pulses"):
            // this line used to recompute
            //     unitsize = ceil(_channel_num / 8)
            // from the count of channels the snapshot has enabled. With the
            // CH32H417 in 16-channel mode the device sends 2 BYTES PER SAMPLE
            // (sample_width = SAMPLE_WIDTH_16BIT), while a capture that only
            // enables D0/D1 gives _channel_num = 2 -> unitsize = 1. The
            // payload was then deinterleaved one byte per sample, so every
            // second "sample" was really the upper byte of the previous
            // sample: the stored bit pattern came out as 0x55… (keep every
            // other sample) and the sample count doubled, which also halved
            // the apparent sample rate and doubled the displayed period.
            // The glitch filter then saw a 1-sample pulse on every second
            // sample (millions of them), wrote its edits, and the waveform
            // "turned into 0x55" exactly as reported.
            //
            // The driver already reports the correct value in
            // sr_datafeed_logic.unitsize; the async queue must carry it
            // through verbatim instead of second-guessing it. A zero value
            // (driver predating the field) falls back to the old derivation.
            logic.unitsize = payload.unitsize;
            if (logic.unitsize == 0)
                logic.unitsize =
                    static_cast<uint16_t>(((_owner->_channel_num + 7) / 8));
        }

        auto start = std::chrono::steady_clock::now();

        // _mutex is now managed INSIDE append_payload_impl/append_cross_payload
        // (segmented locking: metadata ops hold _mutex, mmap data writes don't).
        // This prevents the async writer from holding _mutex during page faults
        // (which block UI's get_samples).
        if (logic.format == LA_CROSS_DATA)
            _owner->append_cross_payload(logic);
        else
            _owner->append_payload_impl(logic);

        auto end = std::chrono::steady_clock::now();
        _async_bytes_written += payload.length;

        double elapsed_s = std::chrono::duration<double>(end - start).count();
        if (elapsed_s > 0) {
            double mbps = (static_cast<double>(payload.length) / (1024.0 * 1024.0)) / elapsed_s;
            // Exponential moving average for smoothing UI
            double old = _async_write_speed_mbps.load();
            if (old == 0.0) _async_write_speed_mbps = mbps;
            else _async_write_speed_mbps = old * 0.8 + mbps * 0.2;
        }

        // P2: 归还槽位 —— 必须在 append_* 完全消费完 payload 之后。
        // heap 兜底路径（payload.slot == nullptr）无需归还。
        if (payload.slot != nullptr) {
            {
                std::lock_guard<std::mutex> lock(_async_mutex);
                _slot_pool.release(payload.slot);
                payload.slot = nullptr;
            }
            // 唤醒可能在等空闲槽位的 feed 线程（notify_one 避免惊群）。
            _async_drain_cv.notify_one();
        }

        _async_busy.store(false);
    }
}
