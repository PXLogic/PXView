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
 * Foundation, Inc., 51 Franklin St, Boston, MA  02110-1301 USA
 */

#include "pv/session/tabcontext.h"
#include "pv/session/sigsession.h"
#include "pv/core/documentregistry.h"
#include "pv/view/view.h"
#include "pv/view/signal/signal.h"
#include "pv/data/document/sessiondocument.h"
#include "pv/session/deviceagent.h"
#include "pv/base/log.h"
#include "pv/base/ZipMaker.h"
#include <QDebug>
#include <algorithm>

namespace pv {

int TabContext::_next_session_id = 1;

TabContext::TabContext(view::View *view, SigSession *session, data::SessionDocument *doc,
                       size_t doc_index, core::DocumentRegistry *registry) :
    _view(view),
    _session(session),
    _document(doc),
    _doc_index(doc_index),
    _doc_registry(registry),
    _title(QString("Session %1").arg(_next_session_id)),
    _file_path(""),
    _state(State::LIVE),
    _timestamp(QDateTime::currentDateTime())
{
    _next_session_id++;
    if (_doc_index != SIZE_MAX)
        _owned_doc_indices.push_back(_doc_index);
}

TabContext::~TabContext()
{
    // phase 2 + rebind model v3: drop the REGISTRY reference for documents
    // created by this tab. Strong references held by other tabs keep a
    // document alive regardless of ordering — there is no detach-before-
    // destroy requirement anymore; a document dies when the last holder
    // (registry or tab) drops it.
    if (_doc_registry) {
        for (size_t idx : _owned_doc_indices)
            _doc_registry->release_document(idx);
    }
    _borrow_doc.reset();   // 借用随 tab 死亡解除（不延长被借用文档寿命）
    _doc_ref.reset();
    _document = nullptr;
    _doc_index = SIZE_MAX;
}

// ---- Shared-reference ownership bookkeeping (rebind model v3) ----

bool TabContext::owns_doc_index(size_t idx) const
{
    return idx != SIZE_MAX &&
           std::find(_owned_doc_indices.begin(), _owned_doc_indices.end(),
                     idx) != _owned_doc_indices.end();
}

void TabContext::mark_document_owned(size_t idx)
{
    if (idx != SIZE_MAX && !owns_doc_index(idx))
        _owned_doc_indices.push_back(idx);
}

// 数据模型重构步骤6：unpin_document / invalidate_device / owns_document 已
// 删除——所有权不可变，文档不在 tab 间流动，借用由 release_borrow() 解除。

// ---- 文档换绑（仅用于"本 tab 自己的文档被销毁/失效"的重建路径）----

void TabContext::rebind_document(std::shared_ptr<data::SessionDocument> doc,
                                 size_t doc_index)
{
    // 不再 pin 旧绑定：本 tab 始终只有一个自己的文档，旧文档要么随 tab 死
    // 亡（release_document），要么由 registry 强引用保活。
    _doc_ref = std::move(doc);
    _document = _doc_ref.get();
    _doc_index = doc_index;
}

void TabContext::make_live()
{
    _state = State::LIVE;
}

bool TabContext::file_has_embedded_decoders() const
{
    // Memoise per path: a restored workspace calls this once when the tab is
    // lazily reopened, but the answer is stable for the lifetime of the path.
    if (_embedded_decoders_cache >= 0 && _embedded_decoders_probed == _file_path)
        return _embedded_decoders_cache != 0;

    _embedded_decoders_probed = _file_path;
    _embedded_decoders_cache = 0;   // pessimistic default: assume none

    if (_file_path.isEmpty())
        return false;

    // Both .pxl and .sr are zip containers; GetInnterFileData() returns a null
    // handle when the member is absent. A non-zip file (VCD/CSV) simply has no
    // archive -> false. The "decoders" member exists ONLY in containers PXView
    // wrote itself (Save), which is precisely the set that needs no replay.
    std::string path = _file_path.toStdString();
    ZipReader rd(path.c_str());
    if (rd.HaveArchive() && rd.GetInnterFileData("decoders") != nullptr)
        _embedded_decoders_cache = 1;

    pxv_info("TabContext::file_has_embedded_decoders('%s') = %d",
             _file_path.toUtf8().constData(), _embedded_decoders_cache);
    return _embedded_decoders_cache != 0;
}

bool TabContext::has_data()
{
    return _document && _document->has_data();
}

void TabContext::activate()
{
    // Session-Centric 阶段8：bind(ctx) 语义链。
    // 本函数即"View 换绑到本 tab 的 SessionContext"的完整语义，五段依次
    // 执行（行为与重组前完全一致，仅显式化命名阶段）。阶段1 起 TabSwitch
    // 不再走全局摧毁管线，全程零全局副作用。
    pxv_info("TabContext::activate() bind(ctx) doc=%p handle=%llu%s",
             reinterpret_cast<void*>(_document), (unsigned long long)_device_handle,
             is_borrowing() ? " (borrowing)" : "");
    restore_device_for_this_tab();   // 1) 恢复本 tab 表达的设备（含借用）
    claim_active_document();         // 2) 认领 active document（所有权）+
                                     //    渲染文档（借用时=借用文档）
    _state = State::LIVE;
    apply_device_intent();           // 3) 应用设备意图（配置→模型→布局）
    restore_view_data();             // 4) 数据绑定裁决
    finalize_view();                 // 5) 视图收尾
}

// ---- bind(ctx) 语义链实现（自 activate() 逐段迁移） ----

// 1) Restore this tab's device BEFORE any config/data work below.
//
// DeviceAgent holds exactly ONE active device, shared by every tab. A tab
// that opened a file (.pxl, or an imported VCD/CSV/...) owns a virtual
// device; tabbing away switches the global device to the other tab's.
// apply_signal_config() / reload() further down both read and write the
// CURRENT device's sr_channels, so running them against a foreign device
// writes this tab's channel config onto the wrong channels and reads back
// the wrong channel count — the "tabbing back shows 2 channels with
// default names" bug.
void TabContext::restore_device_for_this_tab()
{
    // 数据模型重构步骤6：借用时表达的是【借用文档的设备】，但本 tab 的身份
    // （_device_handle）不变——恢复失败只解除借用，绝不篡改所有权身份。
    ds_device_handle target = effective_device_handle();
    if (target != NULL_HANDLE && !_session->is_working()) {
        if (_session->get_device()->handle() != target) {
            pxv_info("TabContext::activate() restoring device handle %llu for this tab",
                     (unsigned long long)target);
            if (!_session->set_device(target,
                                      interface::DeviceChangeReason::TabSwitch)) {
                // Device is gone (e.g. closed from the device list). Drop the
                // stale handle so we stop trying to restore it.
                pxv_warn("TabContext::activate() failed to restore device handle %llu",
                         (unsigned long long)target);
                if (is_borrowing() && _borrow_device_handle == target) {
                    // 借用的设备没了（其属主 tab 关闭/文件设备注销）→ 解除
                    // 借用，本 tab 回落自己的数据。
                    pxv_warn("TabContext: borrowed device gone, releasing borrow");
                    release_borrow();
                    // 回落后重试恢复本 tab 自己的设备（TabSwitch 语义即"激活
                    // 本 tab 的设备"），避免后续 apply_device_intent 把本 tab
                    // 的通道配置写到当前全局（外来）设备上。仍失败才置
                    // NULL_HANDLE（走 reload 全量重建兜底）。
                    ds_device_handle own = _device_handle;
                    if (own != NULL_HANDLE &&
                        _session->get_device()->handle() != own &&
                        !_session->set_device(
                            own, interface::DeviceChangeReason::TabSwitch)) {
                        pxv_warn("TabContext::activate() failed to restore own "
                                 "device handle %llu after borrow release",
                                 (unsigned long long)own);
                        _device_handle = NULL_HANDLE;
                    }
                } else {
                    _device_handle = NULL_HANDLE;
                }
            }
        }
    }
}

// 2) R6: 工作中（采集/copy 进行中）跳过 set_active_document，避免覆盖
// capture_owner_document 导致数据归属错乱。END_COLLECT_WORK 时由
// MainWindow 显式调用 set_active_document 恢复当前 tab 归属。
// 数据模型重构步骤6：active document 表达【所有权】（采集数据落在自己的
// 文档，绝不能落进借用的文件池槽）；渲染文档表达"画什么"，供模型访问器
// 解析（见 SessionStateContext::active_document_models）。
void TabContext::claim_active_document()
{
    if (!_session->is_working()) {
        // 借用态下"当前正在操作的会话"就是被借用的文件池槽（渲染/模型/采集
        // 归属三者一致，例如借用 pxl 时按运行 = 重放该文件、数据落回该池
        // 槽）；本 tab 自己的文档仍然完整保留，解除借用即回到它。
        // 【定义行为】文件池槽的重放走同一采集管线，数据代 Live/Frozen 语义
        // 完全适用；借用 tab 激活时统一裁决器的 LiveBuffer 分支绑定实时缓冲。
        data::SessionDocument *rd = render_document();
        _session->set_active_document(rd);
        _session->set_render_document(render_doc_shared());
    }
}

// 4) 数据绑定裁决（数据模型重构步骤7：查表化，唯一裁决点）。
//
// 输入：数据代 gen（执行缓冲归属）+ 渲染文档 rd 的数据状态。
// 裁决表收敛于 DocumentRegistry::resolve_data_binding（与
// ViewDataSync::document_snapshot_source 共用，消除双轨）：
//   Document   → 绑渲染文档（历史数据，唯一真相）
//   LiveBuffer → 绑会话实时缓冲（实时波形，含本 tab 采集 Live 期间激活）
//   None       → 清空（空白 tab 恒定空白）
// 数据落 doc 由 on_rev_end_packet 的拷贝路径唯一负责（步骤7 已删除
// deactivate 归档），因此不再有"空白 tab 继承别的采集代"的来源。
void TabContext::restore_view_data()
{
    // QML/headless tab（view == nullptr，QML 迁移 Phase 2.1 起支持）：无渲染
    // 层可绑定。本函数尾部的显示状态迁移（set_stopped_status/set_init_status）
    // 只服务于 View 绘制管线（is_stopped_status 的 28 个读取点），无 View 时
    // 一并跳过，避免扰动全局显示状态。
    if (!_view) {
        pxv_info("TabContext::restore_view_data() no view, skip data binding");
        return;
    }
    // 数据模型重构步骤6：绑定【渲染文档】（借用时=借用的文件池槽）。
    data::SessionDocument *rd = render_document();
    // 【绑定修复】tab 渲染身份在此无条件建立：ViewDataSync::document_snapshot_source
    // 的统一裁决器以 _document 识别"本 tab 自己的采集"（owned_by_me /
    // doc_collecting / gen_owner_is_render_doc 三项输入均以它为前提）。
    // 此前 None 分支不绑定，rd 尚无数据的首次采集会被误判为外来采集 →
    // document_snapshot_source() 返回 nullptr → capture_init/进度条/ruler
    // 整场空白，二次采集（CopyToDocDone 补绑后）才恢复。空文档绑定是平凡
    // 操作（set_data_document 对无数据文档仅设置指针后早退，所有 document_ptr()
    // 使用点均带 null+has_data 双守护）。
    _view->set_data_document(rd);
    // 数据代取加锁快照（值拷贝），经统一裁决器查表（唯一裁决点）。
    const auto gen = _session->document_registry()->data_generation();
    const auto verdict = core::DocumentRegistry::resolve_data_binding(
        gen,
        /*gen_owner_is_render_doc=*/rd && gen.owner_doc.lock().get() == rd,
        /*render_doc_has_data=*/rd && rd->has_data(),
        /*render_doc_is_collecting=*/rd && rd->is_collecting(),
        /*owned_by_me=*/
        rd && _session->document_registry()->get_capture_owner_document() == rd,
        /*global_working=*/_session->is_working() &&
            _session->is_realtime_refresh(),
        /*session_have_view_data=*/_session->have_view_data());

    if (verdict == core::DocumentRegistry::DataBindingSource::Document) {
        // rd 已在函数头部绑定（身份 + 数据绑定一体）；此处只补通道状态回写。
        auto &sigs = _view->get_own_signals();
        for (auto &sig : sigs) {
            auto s = sig.get();
            if (s && s->model()) {
                // Signal::set_enabled() already writes back to SignalModel and sr_channel
                s->model()->set_enabled(s->enabled());
            }
        }
        // 文档→显示层状态同步：per-tab 显示状态（不再写全局 ST_*——全局
        // 保留为 CaptureEngine 执行层语义，tab 激活不得扰动）。有完整数据
        // = "可显示"，View 绘制管线走 paintSignals 分支绘制文档快照。
        // （doc.data_state 不在此写——状态机 B 的转移点只在
        // acquire/copy/clear 三处。）
        _view->data_sync_delegate()->set_display_status(ST_STOPPED);
    } else if (verdict == core::DocumentRegistry::DataBindingSource::LiveBuffer) {
        // 实时数据：本 tab 自己的采集进行中（含 repeat≥2 帧回边后激活）。
        // 空白 tab / 别的 tab 的采集代永远不会进入此分支。
        _view->set_signal_data_from_source(_session);
        _view->data_sync_delegate()->set_display_status(ST_RUNNING);
    } else {
        pxv_info("TabContext::activate() no data, clearing signal data bindings");
        _view->clear_signal_data();
        // 无任何可显示数据 → 显示层回到"待采集"（ST_INIT）语义（per-tab）。
        _view->data_sync_delegate()->set_display_status(ST_INIT);
    }
}

// 5) 视图收尾：缩放/偏移更新 + 布局刷新通知。
void TabContext::finalize_view()
{
    if (!_view)   // QML/headless tab（view == nullptr）：无视图收尾
        return;
    _view->update_scale_offset();
    _view->signals_changed(nullptr);
    _view->sync_cursors_to_core();
}

// 架构重构 Phase 3：设备意图协议 —— 应用阶段。
// 把本标签页持久化的设备/通道意图（_document 的 SignalConfigStore）应用回
// 全局设备与 Core 模型：apply_signal_config 写设备（CHANNEL_MODE、通道启用/
// 命名等）→ 广播 GUI 刷新。
// 数据模型重构步骤2：模型列表已归本 tab 文档所有，且 activate 第 2 段
// （claim_active_document）已把本文档设为活动文档——全局 signal_models
// 访问器现在解析到的就是本文档的列表，"stash/restore 原位恢复"语义天然
// 成立，无需搬运。设备失效（restore 失败置 NULL_HANDLE，如文件设备被
// 关闭）时才走 reload 全量重建。
// 会话工作中（采集/拷贝）时改为暂存 pending config，待工作结束再应用。
void TabContext::apply_device_intent()
{
    // 数据模型重构步骤6：意图应用于【渲染文档】——借用时应用被借用文件池槽
    // 的通道配置与模型（画的是它的数据），本 tab 自己的文档不受影响。
    data::SessionDocument *rd = render_document();
    if (!rd || !rd->has_signal_config())
        return;

    // 【懒恢复文件 tab：本 tab 设备尚未建立 ⇒ 本轮整体推迟（不 reload、不重建
    // View）】—— 判据与理由详见下方 else 分支内的长注释。此处放在函数作用域
    // 是为了同时闸住末尾的 _view->rebuild_signals_from_config()：Core 侧若
    // 跳过重建而 View 侧照建 16 个信号，同样造成 Core 行数 ≠ View 行数。
    const bool own_device_pending =
        effective_device_handle() == NULL_HANDLE && !file_path().isEmpty() &&
        !rd->is_file_device_slot();

    if (!_session->is_working()) {
        pxv_info("TabContext::apply_device_intent() work_mode=%d ch_count=%d%s",
            rd->get_signal_config().work_mode,
            static_cast<int>(rd->get_signal_config().channels.size()),
            is_borrowing() ? " (borrowed doc)" : "");
        rd->apply_signal_config();
        // 数据模型重构步骤2 修正：原位恢复的前提是【本文档真的持有模型】。
        // 新建 tab / 首次激活的文档列表为空（旧机制靠 stash 缺失回退到
        // reload 来构建），必须走 reload 构建，否则核心模型为 0 —— 采集被
        // capturemanager 判空拒绝、dock/表头无通道，只剩 View 按 config 造的
        // 临时信号（表象："新建标签一个通道也没有"）。
        //
        // 三个分支的判据（互斥、自上而下收敛）：
        //   1) own_device_pending —— 懒恢复的文件 tab，本 tab 设备尚未建立。
        //      生命周期：on_tab_changed → activate()【第 1 次】(此刻本 tab 设备
        //      还不存在；restore_device_for_this_tab() 因 target==NULL_HANDLE
        //      空转，全局设备仍是【上一个 tab】的，如 Hantek .sr 8ch/8MHz)
        //      → reload_file_into_context() (才 set_file 建立本 tab 设备)
        //      → activate()【第 2 次】(handle 有效，正常应用意图)。
        //      若第 1 次就贸然 reload()，reload 读【当前全局设备】的
        //      mode/channel_count/samplerate ⇒ Core 按 8ch 建模型，View 侧却按
        //      rd 的 16ch config 建 16 个信号，Core 行数 ≠ View 行数 ⇒ viewport
        //      解码注解按错误行高绘制而错位（dock 表格用解码器绝对时间戳故仍
        //      正确）——即"解码到了不相关的那个 tab"。故本轮整体跳过，交给
        //      第 2 次 activate()。
        //   2) handle 有效且文档已持模型 —— 零重建，仅重绑数据快照 + 广播。
        //   3) 兜底 —— 无 file_path 的真·新 tab，或设备句柄已失效（被关闭）：
        //      reload() 是"按当前设备状态重建模型"的正确语义。
        if (own_device_pending) {
            pxv_info("TabContext::apply_device_intent() file tab device not yet "
                     "established (handle=%llu, path='%s'), deferring rebuild "
                     "to the post-reload activate()",
                     (unsigned long long)effective_device_handle(),
                     file_path().toUtf8().constData());
        } else if (effective_device_handle() != NULL_HANDLE &&
                   !rd->signal_models().empty()) {
            // 模型对象随文档保活（零重建）。仅非文件设备池槽需要重绑当前
            // view_data 快照（解码/测量数据源恢复）——池槽的模型自带本槽
            // 快照（VCD/pxl 数据），绝不能绑全局执行缓冲（别的设备的数据）。
            if (!rd->is_file_device_slot())
                _session->attach_data_to_current_view_buffer();
            // 纯通知（命令/通知拆分）：意图应用路径的模型状态已就位，无需
            // 命令阶段；广播仅让 dock 重读驱动刷新。
            _session->broadcast_async<interface::DeviceOptionsUpdated>({});
        } else {
            // 兜底全量重建：无 file_path 的空 tab（首次采集前的真·新 tab）、
            // 或设备句柄已失效（restore 失败置 NULL_HANDLE，如文件设备被
            // 关闭）——此时 reload 是"按当前设备状态重建模型"的正确语义。
            // 文件 tab 若设备尚未建立已在上面 own_device_pending 分支拦住。
            _session->reload();
            // R2: reload 重建 SignalModel 后，从 _signal_config 恢复 trig_type。
            // （转发语义下 reload 的 old_model 查找读到的就是本渲染文档旧列表，
            // 但设备已失效重建，仍以文档配置为准覆盖。）
            for (const auto &ch : rd->get_channels()) {
                auto m = _session->get_signal_by_index(ch.index, ch.type);
                if (m)
                    m->set_trig_type(ch.trig_type);
            }
            // 命令阶段（上方显式 reload()）已完成状态收敛；此处广播为纯通知
            // （命令/通知拆分）：GUI 消费方只做通道名/布局收割与 dock 刷新。
            _session->broadcast_async<interface::DeviceOptionsUpdated>({});
        }
    } else {
        pxv_info("TabContext::apply_device_intent() session working, "
                 "saving pending config");
        rd->set_pending_config(rd->get_signal_config());
    }
    if (_view && !own_device_pending) {
        // 设备意图的 Core 侧（apply_signal_config/reload）已在上方完成，
        // 这里只做 View 层信号重建；QML/headless tab（view == nullptr）跳过。
        // own_device_pending 时跳过：本 tab 设备尚未建立，Core 侧本轮刻意不
        // 重建（见下方注释），View 侧也不得抢跑，否则 Core/View 行数分叉。
        _view->rebuild_signals_from_config(rd->get_signal_config());
        pxv_info("TabContext::apply_device_intent() rebuild done, own_signals=%d",
            static_cast<int>(_view->get_own_signals().size()));
    } else if (!_view) {
        pxv_info("TabContext::apply_device_intent() no view, skip signal rebuild");
    }
}

void TabContext::deactivate()
{
    pxv_info("TabContext::deactivate() doc=%p", _document);
    // 架构重构 Phase 3：设备意图协议 —— 收割阶段（详见 harvest_device_state）。
    harvest_device_state();
    // 数据模型重构步骤7：deactivate 归档已删除。数据落 doc 由
    // on_rev_end_packet 的拷贝路径唯一负责（数据代 Frozen → owner doc），
    // 归档曾是"空白 tab 继承别的采集代"（时有时无的数据）的来源。
    _state = State::HISTORICAL;
}

// --- 渲染借用（数据模型重构步骤6）---

void TabContext::borrow_document(std::shared_ptr<data::SessionDocument> doc,
                                 ds_device_handle handle)
{
    if (!doc || doc.get() == _document) {
        // 借用自己 = 解除借用（回到本 tab 数据）。
        release_borrow();
        return;
    }
    _borrow_doc = std::move(doc);
    _borrow_device_handle = handle;
    pxv_info("TabContext: borrowing doc=%p (device %llu) for tab doc=%p",
             reinterpret_cast<void*>(_borrow_doc.get()), (unsigned long long)handle,
             reinterpret_cast<void*>(_document));
}

void TabContext::release_borrow()
{
    if (!_borrow_doc)
        return;
    pxv_info("TabContext: releasing borrow of doc=%p, back to own doc=%p",
             reinterpret_cast<void*>(_borrow_doc.get()), reinterpret_cast<void*>(_document));
    _borrow_doc.reset();
    _borrow_device_handle = NULL_HANDLE;
    _borrow_label.clear();
}

// 数据模型重构步骤7：archive_session_data_if_owned 已删除——数据落 doc 由
// on_rev_end_packet 拷贝路径唯一负责（数据代 Frozen → owner doc）。

// 架构重构 Phase 3：设备意图协议 —— 收割阶段。
// 把当前 SignalModel 通道状态（enabled/名称/vfactor/trig_type 等）与 View 侧
// 几何镜像（v_offset/own_height 等）回写本标签页的 _document 意图存储。
// 顺序权威在 Core：view_index 已由 SignalLayoutModel 持有，
// save_signal_config()/save_decoder_layout() 只合并几何、不覆盖已登记键的
// view_index。切走后全局设备可被其他标签页自由切换，本标签页状态完整保存于
// 文档中，activate() 时经 apply_device_intent() 原样恢复。
void TabContext::harvest_device_state()
{
    // 数据模型重构步骤6：借用态下当前设备/模型都属于被借用的文档，收割会把
    // 文件池槽的通道状态写进本 tab 文档（污染），且本 tab 自己的模型本来就
    // 完整保存在自己的文档上——直接跳过。
    if (!_document || is_borrowing())
        return;

    std::map<pv::data::ChannelLayoutKey, pv::data::ChannelLayoutState>
        channel_layout;
    if (_view) {
        for (auto &sig : _view->get_own_signals()) {
            data::ChannelLayoutState layout;
            layout.view_index = sig->get_view_index();
            layout.v_offset = sig->get_v_offset();
            layout.own_height = sig->get_own_height();
            channel_layout[{sig->signal_type(), sig->get_index()}] = layout;
        }
        // 解码器布局随本 tab 文档收割（与信号同一时机）——per-tab 解码器
        // 顺序/高度从此存在 workspace.json；.pxc hint 仅作设备档案出生回退，
        // 顺带在此同步（capture 内部回写）。
        _document->save_decoder_layout(_view->capture_decoder_layout());
    }
    // R2: 传入 SignalModel 列表，保存 Logic 通道 trig_type
    // UI 布局状态经 channel_layout 持久化到 ChannelConfig
    _document->save_signal_config(_session->get_signal_models_snapshot(),
                                  channel_layout);
    // 数据模型重构步骤2：不再 stash——模型列表本来就归本文档所有
    // （全局访问器转发到活动文档，本 tab 仍是活动文档），切走后对象随文档
    // 保活，activate 时经转发直接可见（零搬运、零空窗期）。
}

} // namespace pv
