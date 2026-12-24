#include "pv/core/datafeedparser.h"

#include "pv/core/capturemanager.h"
#include "pv/core/decodetaskmanager.h"
#include "pv/core/documentregistry.h"
#include "pv/core/eventbus.h"
#include "pv/core/filterprocessor.h"
#include "pv/core/sessionstatecontext.h"
#include "pv/session/sigsession.h"  // SessionData full definition
#include "pv/data/snapshot/analogsnapshot.h"
#include "pv/data/snapshot/dsosnapshot.h"
#include "pv/data/snapshot/logicsnapshot.h"
#include "pv/data/stack/mathstack.h"
#include "pv/data/stack/spectrumstack.h"
#include "pv/base/log.h"

#include <QDateTime>
#include <cassert>

namespace pv {
namespace core {

DataFeedParser::DataFeedParser(EventBus *bus, ISessionState *state, ISessionCoordination *coord)
    : _event_bus(bus), _state(state), _coord(coord) {}

DataFeedParser::~DataFeedParser() {}

void DataFeedParser::feed_in_header(const sr_dev_inst *sdi) {
  (void)sdi;
  _coord->receive_header();
}

void DataFeedParser::feed_in_meta(const sr_dev_inst *sdi,
                                  const sr_datafeed_meta &meta) {
  (void)sdi;

  for (const GSList *l = meta.config; l; l = l->next) {
    const sr_config *const src = reinterpret_cast<const sr_config*>(l->data);
    if (!src || !src->data)
      continue;
    switch (src->key) {
    case SR_CONF_SAMPLERATE:
      // Data files report their rate here: binary.c sends it right after the
      // first chunk, csv.c in flush_samplerate() (from the samplerate option or
      // from in-row timestamps), VCD/saleae from their file header. An imported
      // sdi has no driver, so DeviceAgent cannot ask anyone else -- publish it
      // or the SamplingBar/ruler keep working with 0 (that was the reason
      // imported files showed no sample rate while .pxl did).
      if (g_variant_is_of_type(src->data, G_VARIANT_TYPE_UINT64)) {
        const uint64_t rate = g_variant_get_uint64(src->data);
        if (rate > 0) {
          _state->device_agent().set_file_samplerate(rate);
          // Paint scale of the current view (samples per pixel) follows the
          // acquisition's rate; the rate just became known.
          _coord->set_cur_snap_samplerate(rate);
        }
      } else {
        // A future module handing over another numeric type should not be
        // silently ignored (get_uint64() on a mistyped variant is an abort()).
        pxv_warn("DataFeedParser: SR_CONF_SAMPLERATE payload type is '%s', "
                 "expected 't'",
                 g_variant_get_type_string(src->data));
      }
      break;
    }
  }
}

void DataFeedParser::feed_in_trigger() {
  // Upstream SR_DF_TRIGGER has NO payload (fork ds_trigger_pos removed).
  // Query the real trigger sample position from the driver via the
  // PXView-local SR_CONF_TRIGGER_POS key. PXLogic exposes it (returns
  // devc->trigger_pos_set); other devices return 0 (start-of-capture
  // fallback, matching prior behavior). device_agent() returns a
  // reference (never nullptr); the no-device case is handled inside
  // get_config (returns false → get_trigger_pos returns 0).
  //
  // Note: For DSO mode, the demo driver does NOT emit SR_DF_TRIGGER —
  // the trigger position is carried inside each SR_DF_DSO packet via
  // sr_datafeed_dso::trig_offset, and is processed in feed_in_dso().
  // For real DSO hardware (PXLogic), SR_DF_TRIGGER may still be emitted
  // in DSO mode, so we no longer exclude DSO here — the driver query
  // path is harmless if unsupported (returns 0).
  _coord->set_hw_replied(true);

  // Set trigger flag for ALL modes (including DSO). Previously DSO was
  // excluded, which caused _trigger_flag to stay false → trigd() returns
  // false → paint_prepare() skipped trigger-search → set_trig_hoff(0),
  // and viewport "Trig'd" status display was permanently wrong.
  _coord->set_trigger_flag(true);

  // Memory-safety: capture_data() can return nullptr during early init.
  auto *cd = _state->capture_data();
  if (!cd) {
    pxv_warn("feed_in_trigger: capture_data is nullptr");
    return;
  }

  // Read the trigger position reported by the driver.
  cd->_trig_pos = _state->device_agent().get_trigger_pos();

  // Update trig position for current view.
  if (cd == _state->view_data()) {
    _coord->receive_trigger(cd->_trig_pos);
  }
}

void DataFeedParser::feed_in_logic(const sr_datafeed_logic &o) {
  // P2: a non-zero length with a nullptr data pointer would make the underlying
  // LogicSnapshot memcpy into/append from an invalid address → segfault.
  if (o.length > 0 && o.data == nullptr) {
    pxv_err("feed_in_logic: length=%llu but data is NULL",
            (unsigned long long)o.length);
    return;
  }
  // Memory-safety: capture_data() can return nullptr during early init.
  auto *cd = _state->capture_data();
  if (!cd) {
    pxv_warn("feed_in_logic: capture_data is nullptr");
    return;
  }
  if (cd->get_logic()->memory_failed()) {
    pxv_err("Unexpected logic packet");
    return;
  }

  if (!_state->is_triged() && o.length > 0) {
    _coord->set_is_triged(true);
    _coord->set_trig_time(QDateTime::currentDateTime());
  }

  if (cd->get_logic()->last_ended()) {
    cd->get_logic()->set_loop(
        _capture_mgr->is_loop_mode());

    // ═══════════════════════════════════════════════════════════════════
    // FUNDAMENTAL FIX: Stop all decoder threads BEFORE first_payload()
    // modifies the snapshot.
    //
    // Root cause of repeat-mode SIGSEGV chain:
    //   copy_data_to_document() is zero-copy (shared_ptr sharing) →
    //   document's LogicSnapshot == capture's LogicSnapshot (same object) →
    //   decoder threads hold raw pointers (di->inbuf) into mmap leaf blocks →
    //   next capture's first_payload + append_payload modify the snapshot →
    //   decoder reads stale/decommitted pages → SIGSEGV.
    //
    // Previous patches tried to prevent decommit at each crash site
    // (calc_mipmap, first_payload else branch, MmapAllocator reuse),
    // but each fix just moved the crash to the next code path that
    // touches the same shared memory.
    //
    // This fix addresses the ROOT CAUSE: stop decoder threads before
    // the snapshot is modified, establishing a strict protocol:
    //   1. Capture writes to snapshot (mutable)
    //   2. Capture ends → snapshot becomes immutable, shared with document
    //   3. Decoder reads from immutable snapshot (safe)
    //   4. Next capture starts → STOP decoder → snapshot becomes mutable again
    //   5. Go to 1
    //
    // We stop decoders HERE (on the datafeed thread, which receives data
    // from the device) rather than in TrigNextCollect (on the main thread)
    // to avoid blocking the UI. The datafeed thread can afford a brief
    // wait (milliseconds) for the decoder to finish its current chunk.
    //
    // After clear_all_decode_task():
    //   - Decode worker threads are joined (finished)
    //   - di->inbuf is nullptr (set by decoder after processing)
    //   - di_thread is blocked on got_new_samples_cond (not reading)
    //   - Snapshot is safe to modify
    //
    // Decoders are restarted by RevEndPacket → CopyToDocDone →
    // start_all_decode_tasks() after the new capture completes.
    // ═══════════════════════════════════════════════════════════════════
    // M4 note: clear_all_decode_task() joins decode threads here, which
    // blocks the datafeed thread. This is intentional — the snapshot
    // lifecycle protocol requires decoders to be fully stopped before
    // first_payload() can safely reset the mmap allocator. The join is
    // typically fast (milliseconds) because decoders are designed to
    // stop promptly when stop_decode_work() is called. If a decoder is
    // stuck, clear_all_decode_task() has its own internal timeout via
    // the decode thread's stop flag. No change needed for correctness;
    // the blocking is a deliberate trade-off.
    // 边采边解豁免：Stream 模式下 exec_capture() 已在设备启动后下发了解码
    // 任务，它解码的正是本快照。此时"先停解码再改快照"的协议不适用（它保护
    // 的是"上一帧的解码线程还在读即将被重写的快照"这一场景），掐掉等于刚起
    // 就死。豁免期间的内存安全由 first_payload() 的 able_free=false（见下方
    // bNotFree）与 DecoderStack 的 _pinned_region / 迭代器引用计数保证。
    if (_decode_mgr->has_running_tasks() &&
        !_capture_mgr->is_stream_decode_active()) {
      pxv_info("feed_in_logic: stopping decoder thread(s) before "
               "first_payload (snapshot lifecycle protocol)");
      int runDex = 0;
      _decode_mgr->clear_all_decode_task(runDex);
    }

    // In non-stream mode (view_data == capture_data), always keep leaf
    // blocks mapped (_able_free = false). This protects:
    //   (a) The UI, which reads from view_data via get_samples() without
    //       holding _mutex after the call returns — decommitting a block
    //       the UI is reading would SIGSEGV.
    //   (b) Any decoder thread that might not have fully exited yet
    //       (defense-in-depth even after clear_all_decode_task).
    // In stream mode (view_data != capture_data), the UI reads from
    // view_data (previous capture's buffer), so decommitting blocks in
    // the capture buffer is safe.
    //
    // 边采边解期间必须禁止释放 leaf block：解码线程持有指向 block 内数据的
    // 裸指针（di->inbuf / 迭代器），释放会把它们变成野指针 —— 这正是 V1.5.3
    // 禁用流式解码的崩溃成因。此处与上游 DSView 的
    // `_is_decoding && _view_data == _capture_data` 判据等价，但用显式的
    // 流式解码标志表达，不依赖"解码中"这一瞬时态。
    bool bNotFree =
        (_state->view_data() == cd) || _capture_mgr->is_stream_decode_active();

    cd->get_logic()->first_payload(
        o, _state->device_agent().get_sample_limit(),
        _state->device_agent().get_channels(), !bNotFree);

    // @todo Putting this here means that only listeners querying
    // for logic will be notified. Currently the only user of
    // frame_began is DecoderStack, but in future we need to signal
    // this after both analog and logic sweeps have begun.
    _coord->frame_began();
  } else {
    // Append to the existing data snapshot
    cd->get_logic()->append_payload(o);
  }

  if (cd->get_logic()->memory_failed()) {
    _coord->set_error(SessionStateContext::Malloc_err);
    _coord->session_error();
    return;
  }

  // DSO/ANALOG 模式下可能收到 logic packet（demo 驱动始终发送 logic 数据），
  // 但 get_ch_num(SR_CHANNEL_LOGIC) 返回 0 会导致除零异常。
  const int logic_ch_num = _coord->get_ch_num(SR_CHANNEL_LOGIC);
  if (logic_ch_num > 0) {
    _coord->set_receive_data_len(o.length * 8 / logic_ch_num);
  } else {
    // 无 logic 通道时，按字节长度记录接收数据量
    _coord->set_receive_data_len(o.length);
  }

  _capture_mgr->set_data_updated(true);

  // P0-1 fix: Notify all running decoder stacks that new data is available.
  // This wakes the condition variable in decode_data() immediately instead
  // of waiting for the 1-second timeout.
  if (_decode_mgr) {
    _decode_mgr->notify_data_ready();
  }

  // modernize-core-layer-radical Task 13: emit DataUpdated typed event.
  // feed_in_logic runs on the libsigrok data-feed thread; use broadcast_async
  // to queue on_event(DataUpdated) onto qApp's event loop, so MainWindow's
  // handler runs on the main thread (safe to touch QWidget).
  _event_bus->broadcast_async<interface::DataUpdated>({});
}

void DataFeedParser::feed_in_analog(const sr_datafeed_analog &o) {
  // P2: guard against nullptr data with non-zero sample count (memcpy would crash).
  if (o.num_samples > 0 && o.data == nullptr) {
    pxv_err("feed_in_analog: num_samples=%llu but data is NULL",
            (unsigned long long)o.num_samples);
    return;
  }
  // Memory-safety: capture_data() can return nullptr.
  auto *cd = _state->capture_data();
  if (!cd) {
    pxv_warn("feed_in_analog: capture_data is nullptr");
    return;
  }
  if (cd->get_analog()->memory_failed()) {
    pxv_err("Unexpected analog packet");
    return; // This analog packet was not expected.
  }

  if (cd->get_analog()->last_ended()) {
    // In multi-tab architecture, SigSession::_signals do not have viewports,
    // so we cannot and should not call UI rendering methods on them.

    // first payload
    cd->get_analog()->first_payload(
        o, _state->device_agent().get_sample_limit(),
        _state->device_agent().get_channels());
    _coord->frame_began();
  } else {
    // Append to the existing data snapshot
    cd->get_analog()->append_payload(o);
  }

  if (cd->get_analog()->memory_failed()) {
    _coord->set_error(SessionStateContext::Malloc_err);
    _coord->session_error();
    return;
  }

  // Only track progress for ANALOG mode. In LOGIC/MSO mode the logic
  // packet is the primary data source and already calls
  // set_receive_data_len in feed_in_logic. Counting analog samples here
  // too would multiply _sample_received by (1 + num_analog_channels),
  // making the progress bar reach 100% long before the capture finishes.
  const int mode = _state->device_agent().get_work_mode();
  if (mode == ANALOG) {
    _coord->set_receive_data_len(o.num_samples);
  }
  _capture_mgr->set_data_updated(true);

  // modernize-core-layer-radical Task 13: emit DataUpdated (async, worker thread).
  _event_bus->broadcast_async<interface::DataUpdated>({});
}

void DataFeedParser::feed_in_dso(const sr_datafeed_dso &o) {
  // Hot-path debug logging removed for performance — was printing 40+ lines/sec
  // P2: guard against nullptr data with non-zero sample count (memcpy would crash).
  if (o.num_samples > 0 && o.data == nullptr) {
    pxv_err("feed_in_dso: num_samples=%llu but data is NULL",
            (unsigned long long)o.num_samples);
    return;
  }
  // Memory-safety: capture_data() can return nullptr.
  auto *cd = _state->capture_data();
  if (!cd) {
    pxv_warn("feed_in_dso: capture_data is nullptr");
    return;
  }
  if (cd->get_dso()->memory_failed()) {
    pxv_err("Unexpected dso packet");
    return;
  }

  if (!_state->is_triged() && o.num_samples > 0) {
    _coord->set_is_triged(true);
    _coord->set_trig_time(QDateTime::currentDateTime());
  }

  // Record the sample count BEFORE first_payload/append_payload — needed
  // to compute the absolute trigger position from o.trig_offset (which
  // is relative to the current packet's first sample).
  const uint64_t pre_sample_count =
      cd->get_dso()->get_sample_count();

  if (cd->get_dso()->last_ended()) {
    // first payload
    cd->get_dso()->first_payload(
        o, _state->device_agent().get_ring_sample_count(),
        _state->device_agent().get_channels(),
        _capture_mgr->is_instant(),
        _state->device_agent().is_file());
    _coord->frame_began();
  } else {
    // Append to the existing data snapshot
    cd->get_dso()->append_payload(o);
  }

  if (cd->get_dso()->memory_failed()) {
    _coord->set_error(SessionStateContext::Malloc_err);
    _coord->session_error();
    return;
  }

  // Port from upstream DSView's feed_in_dso (Reference/DSView-master/
  // DSView/pv/sigsession.cpp:1343-1344). Without this, _trigger_flag stays
  // false in DSO mode → trigd() returns false → paint_prepare() skips
  // trigger-search → set_trig_hoff(0), and viewport "Trig'd" status display
  // is permanently wrong. Also, downstream receive_trigger() is never
  // invoked for DSO mode → horizontal trigger cursor stays stale.
  if (o.trig_flag) {
    _coord->set_trigger_flag(true);
    _coord->set_trigger_ch(o.trig_ch);

    // o.trig_offset is the trigger sample offset WITHIN the current DSO
    // packet. Convert to absolute sample index by adding the sample count
    // that existed before this packet was appended. This is the upstream
    // replacement for the fork ds_trigger_pos.real_pos field that the
    // original DSView used in its feed_in_trigger DSO else-branch.
    uint64_t abs_trig_pos = pre_sample_count +
                            (o.trig_offset > 0 ? static_cast<uint64_t>(o.trig_offset) : 0);
    cd->_trig_pos = abs_trig_pos;

    // Update trig position for current view (DSO mode has
    // capture_data == view_data, so the receive_trigger path is taken).
    if (cd == _state->view_data()) {
      _coord->receive_trigger(cd->_trig_pos);
    }
  }

  // Sync the snapshot samplerate so paint_mid's samples_per_pixel uses the
  // current acquisition's samplerate (port from Reference/DSView-master/
  // DSView/pv/sigsession.cpp:1319). Without this, downstream code reading
  // cur_snap_samplerate() may use a stale value (e.g. 0) → samples_per_pixel
  // is incorrect → waveform may render at the wrong scale or not at all.
  const uint64_t cur_samplerate = _state->device_agent().get_sample_rate();
  if (cur_samplerate > 0) {
    _coord->set_cur_snap_samplerate(cur_samplerate);
  }

  // Only track progress for DSO mode. In other modes (LOGIC/MSO/ANALOG)
  // the corresponding primary feed_in_* handler already calls
  // set_receive_data_len. Counting DSO samples here in addition would
  // inflate _sample_received and make the progress bar reach 100% early.
  const int mode = _state->device_agent().get_work_mode();
  if (mode == DSO) {
    _coord->set_receive_data_len(o.num_samples);
  }
  _capture_mgr->set_data_updated(true);

  // modernize-core-layer-radical Task 13: emit DataUpdated (async, worker thread).
  _event_bus->broadcast_async<interface::DataUpdated>({});
}

void DataFeedParser::data_feed_in(const struct sr_dev_inst *sdi,
                                  const struct sr_datafeed_packet *packet) {
  if (!sdi) {
    pxv_warn("%s", "SigSession::data_feed_in: sdi is nullptr");
    return;
  }
  if (!packet) {
    pxv_warn("%s", "SigSession::data_feed_in: packet is nullptr");
    return;
  }
  // Track C1: redundant assert(sdi)/assert(packet) removed —
  // already guarded by nullptr checks + early return above.

  // Static packet counter removed — was only used by the removed timing log.

  ds_lock_guard lock(_state->data_mutex());

  if (_capture_mgr->is_data_lock() && packet->type != SR_DF_END)
    return;

  // Upstream sr_datafeed_packet has no `status` field (fork-only).
  // Error checking is now done via SR_DF_END handling and session stopped
  // callback.

  switch (packet->type) {
  case SR_DF_HEADER:
    feed_in_header(sdi);
    break;

  case SR_DF_META:
    // P2: assert() is compiled out in Release builds — a nullptr payload would
    // dereference and segfault. Guard with a hard early-return instead.
    if (!packet->payload) {
      pxv_err("SR_DF_META packet with NULL payload");
      break;
    }
    feed_in_meta(sdi, *reinterpret_cast<const sr_datafeed_meta*>(packet->payload));
    break;

  case SR_DF_TRIGGER:
    // Upstream SR_DF_TRIGGER has NO payload.
    feed_in_trigger();
    break;

  case SR_DF_LOGIC:
    // P2: see above — never trust payload in Release builds.
    if (!packet->payload) {
      pxv_err("SR_DF_LOGIC packet with NULL payload");
      break;
    }
    feed_in_logic(*reinterpret_cast<const sr_datafeed_logic*>(packet->payload));
    break;

  case SR_DF_ANALOG:
    if (!packet->payload) {
      pxv_err("SR_DF_ANALOG packet with NULL payload");
      break;
    }
    feed_in_analog(*reinterpret_cast<const sr_datafeed_analog*>(packet->payload));
    break;

  case SR_DF_DSO:
    if (!packet->payload) {
      pxv_err("SR_DF_DSO packet with NULL payload");
      break;
    }
    feed_in_dso(*reinterpret_cast<const sr_datafeed_dso*>(packet->payload));
    break;

  case SR_DF_END: {
    // Memory-safety: capture_data() can return nullptr.
    auto *cd = _state->capture_data();
    if (!cd) {
      pxv_warn("SR_DF_END: capture_data is nullptr, skipping");
      break;
    }
    cd->get_logic()->capture_ended();
    cd->get_dso()->capture_ended();
    cd->get_analog()->capture_ended();

    // CRITICAL FIX: fork 迁移遗漏 — 采集正常结束时设置 device_status =
    // ST_STOPPED。旧 fork libsigrok 在 ds_stop_collect 内部会通过 sr_status
    // 结构体设置 device_status；上游 libsigrok 0.6 无此机制，导致
    // _device_status 永远停在 ST_RUNNING/ST_INIT，is_stopped_status() 恒为
    // false，viewport_painter.cpp 的 doPaint 无法进入 paintSignals 分支。
    _state->set_device_status(ST_STOPPED);

    int mode = _state->device_agent().get_work_mode();

    // 数据记录仪(ANALOG)模式：工具栏里选的"采样深度/时长"（如 20s）只是
    // 停止上限，用户手动停止或设备提前结束时，实际落地样本数会远小于该上限。
    // 例：20 MHz × 20 s = 4e8 个样本，但只采到 131072 个（6.55 ms）。
    //
    // 若 SR_DF_END 后视图仍按 4e8 展开，CollectEnd → receive_end() /
    // auto_set_max_scale() 会把 scale 设成"20s 铺满屏宽"，
    // AnalogSignal::paint_mid 的 samples_per_pixel 达到几十万，而
    // get_sample_count() 只有十几万 —— 有效波形被压到不足一个像素，
    // 屏幕上只剩 first_payload 值初始化清零的缓冲画出的 0 电平直线。
    // 采集过程中能看到波形，是因为那时按接收进度绘制。
    //
    // 与 copy_data_to_document() 对 LOGIC 快照用 actual_limits 的思路一致：
    // 结束时把视图的 sample limits 收敛到真实样本数，让 ruler / 缩放 /
    // 保存重开后的时间轴三者一致。
    //
    // 仅适用于实时硬件/demo 采集。文件设备（.pxl 回放）绝不能套用：
    // 回放是分块渐进推送的，加载/tab 切换/重复 Start collect 过程中会话
    // 会在只读了几个 A-0/<block> 时就发一次 SR_DF_END（实测 10s 文件先
    // 只读 524288 个样本）。此时把 _cur_samplelimits 收敛到"已读进度"，
    // ViewDataSync::capture_init() 又会按 cur_sampletime() 把 scale 设成
    // "这段短数据铺满屏宽"，于是 20 MHz 下 131072 样本显示为 6.55 ms、
    // 524288 样本显示为 26 ms —— 也就是"10s 采样保存后重开变成 6ms"。
    // 文件设备的 total samples 来自 header，本身就是真实长度，保持不动。
    const bool replaying_file = _state->device_agent().is_file();
    if (mode == ANALOG && !replaying_file) {
      const uint64_t actual_samples = cd->get_analog()->get_sample_count();
      const uint64_t configured = _coord->cur_samplelimits();
      if (actual_samples > 0 && configured > actual_samples) {
        pxv_info("SR_DF_END: ANALOG capture ended early, actual samples=%llu "
                 "< configured limit=%llu (samplerate=%llu) — shrinking "
                 "view sample limits to the real sample count",
                 (unsigned long long)actual_samples,
                 (unsigned long long)configured,
                 (unsigned long long)_coord->cur_snap_samplerate());
        _coord->set_cur_samplelimits(actual_samples);
      }
    } else if (mode == ANALOG && replaying_file) {
      const uint64_t header_samples =
          _state->device_agent().get_sample_limit();
      pxv_info("SR_DF_END: ANALOG file replay, keeping view sample limits "
               "at %llu (header total samples; replayed so far=%llu)",
               (unsigned long long)_coord->cur_samplelimits(),
               (unsigned long long)cd->get_analog()->get_sample_count());

      // ANALOG 模式不走 RevEndPacket（只有 LOGIC/MSO 会广播），因此
      // SigSession::copy_data_to_document() —— SessionDocument 唯一写入
      // _samplerate / _samplelimits 的地方 —— 在 .pxl 回放时根本不会被调用。
      // 而 ViewDataSync::document_snapshot_source() 在静止查看 tab 时裁决到
      // Document，视图的 cur_sampletime() 于是读到一个 0 或上一次采集遗留的
      // _samplelimits；ViewLayout::limit_scale_offset() 只在 sampletime>0 且
      // samplerate>0 时重算 _maxscale，旧的（例如 6.55ms）上界会一直留着，
      // ruler 与波形被钉死在前 6.5ms、缩放也出不去。
      // 这里把 per-tab 文档的时间轴元数据同步为文件真实值（header），
      // 与 _coord 的 cur_samplelimits 保持同一口径。
      if (auto *reg = _state->document_registry()) {
        data::SessionDocument *doc = reg->get_capture_owner_document()
                                         ? reg->get_capture_owner_document()
                                         : reg->get_active_document();
        if (doc) {
          doc->set_samplerate(_coord->cur_snap_samplerate());
          doc->set_samplelimits(header_samples);
          pxv_info("SR_DF_END: ANALOG file replay, synced document timeline "
                   "to %llu samples @ %llu Hz",
                   (unsigned long long)header_samples,
                   (unsigned long long)_coord->cur_snap_samplerate());
        }
      }
    }

    // Post a message to start all decode tasks.
    if (mode == LOGIC) {
      _event_bus->broadcast_async<interface::RevEndPacket>({});
    } else {
      _state->frame_ended();

      // MSO 模式包含 LOGIC 通道与 ANALOG 通道。LOGIC 模式通过 RevEndPacket 触发
      // copy_data_to_document + CopyToDocDone + set_data_document 来绑定 analog
      // 信号的 _data 指针；MSO 模式走本 else 分支，原代码遗漏了 RevEndPacket 广播，
      // 导致 copy_data_to_document 不执行、analog 信号 _data 恒为 null，
      // paint_mid() 直接 return，模拟通道波形空白。此处补发 RevEndPacket 复用
      // on_event(RevEndPacket) 已有的 MSO 处理分支。
      if (mode == MSO) {
        _event_bus->broadcast_async<interface::RevEndPacket>({});
      }

      // 解码器启动策略：
      //  - MSO 模式：RevEndPacket 路径会在 copy_data_to_document +
      //    CopyToDocDone 之后由 on_event(CopyToDocDone) 启动解码器，故此处
      //    不再重复启动，避免重复 start_all_decode_tasks。
      //  - DSO / ANALOG 模式：无 LOGIC 通道，不触发 RevEndPacket，此处直接
      //    启动解码器。
      // CaptureOwnerGuard 的释放 + EndCollectWork 广播由 SessionStopped 事件
      // 统一处理（在 DeviceAgent worker 线程的 sr_session_run() 返回后触发），
      // 而不再在 SR_DF_END 时提前释放。SR_DF_END 触发时 libsigrok 的 main
      // loop 可能仍在运行，提前释放 guard 会让第二次 sr_session_start() 与
      // 上一次 session 的停止发生竞争。
      // repeat/loop 模式下也由 SessionStopped 处理，但 SessionStopped 只在
      // _is_working 为 true 时才释放 guard —— repeat 模式每帧的 guard 释放
      // 由 TrigNextCollect / stop_capture 路径负责。
      if (mode != MSO) {
        _decode_mgr->start_all_decode_tasks();
      }

      // 架构修复：MSO 模式包含 LOGIC 通道，采集完成后若启用 auto-apply
      // 且有保存的 thresholds，则自动重新应用毛刺滤波。
      // LOGIC 模式走 RevEndPacket 路径已在 on_event(RevEndPacket) 中处理；
      // MSO 模式走本 else 分支，原代码遗漏了 auto-apply。
      // 判定条件与"锁内取配置拷贝、出锁再提交"的纪律统一在
      // FilterProcessor::auto_apply_saved_filter() 里，两条路径共用。
      if (mode == MSO && _state->filter_processor())
        _state->filter_processor()->auto_apply_saved_filter();
    }

    break;
  }
  }

  // Hot-path timing logging removed for performance — was printing on every
  // data feed packet (40+ lines/sec in DSO continuous mode).
}

void DataFeedParser::data_feed_callback_ex(const struct sr_dev_inst *sdi,
                                           const struct sr_datafeed_packet *packet,
                                           void *user_data) {
  if (!user_data) {
    pxv_warn("%s", "SigSession::data_feed_callback_ex: user_data is nullptr");
    return;
  }
  assert(user_data);
  static_cast<DataFeedParser *>(user_data)->data_feed_in(sdi, packet);
}

} // namespace core
} // namespace pv
