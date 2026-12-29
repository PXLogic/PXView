//=============================================================================
//= 回归用例: 实时采集(LA_SPLIT_DATA, 分多包喂入) 后快照内存应逐样本等于源信号
//-----------------------------------------------------------------------------
// 背景（v1.6.8 现场 bug）:
//   用户的 D0 是一路 1.43 Hz 的干净方波（采样率 20 MHz，半周期 ≈ 7e6 个样本），
//   .pxl 落盘的数据经离线 run-length 校验无任何毛刺。但是**实时采集**之后在
//   PXView 里对它做毛刺滤波，弹出框报出海量假毛刺，滤波后波形被写成
//   0x55 交替（"每 2 个样本取 1 个"）。
//
// 复现条件（与现场日志逐条对齐）:
//   * 2 路使能的 logic 通道 → unitsize = 1（每样本 1 字节，交错）
//   * 设备每包恰好送 65536 个样本（= LeafBlockSamples，日志里
//     "[VERIFY] ... samples_left=65536" 与 capture_ended offset 吻合）
//   * 采集深度 400'000'000 样本，但实际只采到约 2.07e8 就停止
//     → 末尾若干包落在同一个未写满的 leaf block 内（"部分填充"）
//
// 断言方式: 采集结束后用 get_samples() 逐样本回读，
//   期望 mem[s] == src[s]，并额外统计"最长的错误连续段"和首个错误位置，
//   失败信息足以直接指认是哪一类错位。
//=============================================================================

#include <QTest>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <libsigrok/libsigrok.h>   // sr_datafeed_logic / sr_channel / GSList

// ── xlog stub: logicsnapshot.cpp 经 log.h 引用 pxv_log + xlog_* ──
#include "log/xlog.h"
xlog_writer *pxv_log = nullptr;
extern "C" {
int xlog_err(xlog_writer *w, const char *, ...) { (void)w; return 0; }
int xlog_warn(xlog_writer *w, const char *f, ...)
{
    (void)w;
    va_list ap; va_start(ap, f);
    fprintf(stderr, "[pxv_warn] "); vfprintf(stderr, f, ap); fprintf(stderr, "\n");
    va_end(ap);
    return 0;
}
int xlog_info(xlog_writer *w, const char *f, ...) { (void)w; (void)f; return 0; }
int xlog_dbg(xlog_writer *w, const char *, ...) { (void)w; return 0; }
int xlog_detail(xlog_writer *w, const char *, ...) { (void)w; return 0; }
}

#include "pv/data/snapshot/logicsnapshot.h"

using namespace pv::data;

namespace {

constexpr uint64_t kLeafBlockSamples = 1 << 24;   // ScaleLevel(4) * ScalePower(6)
constexpr uint64_t kPacketSamples = 65536;        // 设备每包样本数(现场日志)
constexpr uint64_t kTotalDepth = 400000000ULL;    // 采集深度上限(现场日志)
constexpr uint64_t kRealSamples = 207290368ULL;   // 现场实际采到的样本数
constexpr uint64_t kHalfPeriod = 7000000ULL;      // ≈7e6 样本/半周期 @20MHz

// 构造 interleaved (LA_SPLIT_DATA, unitsize=1) 的一段数据。
// bit0 = D0, bit1 = D1。
std::vector<uint8_t> build_packet(uint64_t start_sample, uint64_t n,
                                  const std::function<bool(uint64_t)> &d0,
                                  const std::function<bool(uint64_t)> &d1)
{
    std::vector<uint8_t> d(n);
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t s = start_sample + i;
        uint8_t v = 0;
        if (d0(s)) v |= 0x01;
        if (d1(s)) v |= 0x02;
        d[i] = v;
    }
    return d;
}

struct Fixture {
    std::vector<sr_channel> chs;
    std::vector<GSList> nodes;

    explicit Fixture(size_t ch_count) : Fixture(make_range(ch_count), {})
    {
    }

    static std::vector<int> make_range(size_t n)
    {
        std::vector<int> v(n);
        for (size_t i = 0; i < n; ++i) v[i] = static_cast<int>(i);
        return v;
    }

    // 非连续/任意物理通道号：physical[i] 是第 i 个启用通道的设备通道号。
    // 设备按物理通道号排位（D0 = bit0，D9 = bit9），启用顺序不改变位位置。
    Fixture(std::vector<int> physical, std::initializer_list<int>)
        : chs(physical.size()), nodes(physical.size())
    {
        for (size_t i = 0; i < physical.size(); ++i) {
            chs[i].index = physical[i];
            chs[i].type = SR_CHANNEL_LOGIC;
            chs[i].enabled = TRUE;
            chs[i].name = nullptr;
            nodes[i].data = &chs[i];
            nodes[i].next = (i + 1 < physical.size()) ? &nodes[i + 1] : nullptr;
        }
    }
};

// 按设备真实节奏分包喂入：first_payload 负责第一包，其余走 append_payload。
// 每包都完整走一遍 enqueue → async worker → append_payload_impl 真实路径。
void feed_capture(LogicSnapshot &snap, Fixture &fx,
                  uint64_t total_samples, uint64_t real_samples,
                  const std::function<bool(uint64_t)> &d0,
                  const std::function<bool(uint64_t)> &d1)
{
    bool first = true;
    for (uint64_t pos = 0; pos < real_samples; pos += kPacketSamples) {
        const uint64_t n = std::min(kPacketSamples, real_samples - pos);
        std::vector<uint8_t> pkt = build_packet(pos, n, d0, d1);

        sr_datafeed_logic l{};
        l.length = pkt.size();
        l.unitsize = 1;
        l.format = 0;   // LA_SPLIT_DATA
        l.data = pkt.data();

        if (first) {
            snap.first_payload(l, total_samples, &fx.nodes[0], true);
            first = false;
        } else {
            snap.append_payload(l);
        }
    }
    snap.capture_ended();
}

// 逐样本回读并校验，返回首次失配的样本号（无失配返回 UINT64_MAX）。
//
// get_samples() 的返回区间永不跨 leaf block，且 p[0] 对应样本 (start & ~7)，
// 所以这里按 leaf block 分段推进，用 get_sample() 取值 —— 与渲染/解码
// 读路径完全一致（不经任何"相信写入机"的捷径）。
uint64_t first_mismatch(LogicSnapshot &snap, uint64_t n_samples,
                        const std::function<bool(uint64_t)> &d0,
                        const std::function<bool(uint64_t)> &d1,
                        int *bit = nullptr, bool *got = nullptr)
{
    for (uint64_t base = 0; base < n_samples; base += kLeafBlockSamples) {
        const uint64_t blk_end = std::min(base + kLeafBlockSamples, n_samples) - 1;
        uint64_t end = blk_end;
        void *lbp = nullptr;
        const uint8_t *p = snap.get_samples(base, end, 0, &lbp);
        if (p == nullptr)
            return base;   // 读不到 = 同样算失配，位置指向该块首样本
        if (end < base)
            return base;
        for (uint64_t s = base; s <= end; ++s) {
            const bool bit0 = snap.get_sample(s, 0) != 0;
            const bool bit1 = snap.get_sample(s, 1) != 0;
            if (bit0 != d0(s)) {
                if (bit) *bit = 0;
                if (got) *got = bit0;
                return s;
            }
            if (bit1 != d1(s)) {
                if (bit) *bit = 1;
                if (got) *got = bit1;
                return s;
            }
        }
    }
    return UINT64_MAX;
}

} // anonymous namespace

class TestLogicSnapshotLiveFill : public QObject
{
    Q_OBJECT

private slots:
    // 核心回归: 实时采集后内存必须逐样本等于源信号
    void test_live_capture_matches_source();

    // 控制组: 一次性喂入（不跨包）—— 若这条也失败，说明问题与分包无关
    void test_single_shot_matches_source();

    // 诊断: 多包、每包 64 对齐，尾包落在 leaf block 中间（最小化复现包）
    void test_multi_packet_partial_leaf();

    // 诊断: 单包跨 leaf block 边界（暴露 offset/8 向下取整错位）
    void test_cross_leaf_in_single_packet();

    // 回归: 16 通道模式下只启用 2 路 -> 每样本仍是 2 字节（v1.6.8 根因）
    void test_unitsize_from_device_not_enabled_channels();

    // unitsize=2 + 按设备节奏多包 + 非 64 对齐末包（覆盖残余字节路径）
    void test_unitsize2_multi_packet_unaligned_tail();

    // 非连续物理通道 D0+D9：位位置必须按物理通道号，不能按启用序号
    void test_noncontiguous_channels_use_physical_index();

    // 单通道 + unitsize=1（8 通道模式）
    void test_single_channel_unitsize1();
};

void TestLogicSnapshotLiveFill::test_live_capture_matches_source()
{
    // 现场信号: D0 = 1.43 Hz 方波，D1 = 恒低。
    auto d0 = [](uint64_t s) {
        return ((s / kHalfPeriod) & 1ULL) == 0ULL;
    };
    auto d1 = [](uint64_t) { return false; };

    LogicSnapshot snap;
    Fixture fx(2);
    feed_capture(snap, fx, kTotalDepth, kRealSamples, d0, d1);

    int bit = -1;
    bool got = false;
    const uint64_t bad = first_mismatch(snap, kRealSamples, d0, d1, &bit, &got);

    if (bad != UINT64_MAX) {
        QByteArray msg;
        msg += QString("首个失配样本 #%1 (bit%2, 期望 %3 实得 %4), 该样本所在 leaf block 内偏移 %5")
                   .arg((qulonglong)bad).arg(bit)
                   .arg(d0(bad) ? 1 : 0).arg(got ? 1 : 0)
                   .arg((qulonglong)(bad % kLeafBlockSamples)).toUtf8();
        QFAIL(msg.constData());
    }
    QCOMPARE(static_cast<qulonglong>(snap.committed_sample_count()),
             static_cast<qulonglong>(kRealSamples));
}

void TestLogicSnapshotLiveFill::test_single_shot_matches_source()
{
    // 一次性把全部数据交给 first_payload（不分包），走同一条 impl 路径但
    // 只经历一次 Phase 1-5，用于区分"分包状态机"与"单次填充"两类缺陷。
    auto d0 = [](uint64_t s) {
        return ((s / kHalfPeriod) & 1ULL) == 0ULL;
    };
    auto d1 = [](uint64_t) { return false; };

    const uint64_t n = kLeafBlockSamples * 2 + 99999;   // 跨 leaf block + 奇数尾巴
    std::vector<uint8_t> data = build_packet(0, n, d0, d1);

    LogicSnapshot snap;
    Fixture fx(2);
    sr_datafeed_logic l{};
    l.length = data.size();
    l.unitsize = 1;
    l.format = 0;
    l.data = data.data();
    snap.first_payload(l, n, &fx.nodes[0], true);
    snap.capture_ended();

    int bit = -1;
    bool got = false;
    const uint64_t bad = first_mismatch(snap, n, d0, d1, &bit, &got);
    if (bad != UINT64_MAX) {
        QFAIL(qPrintable(QString("首个失配样本 #%1 (bit%2, 期望 %3 实得 %4)")
                             .arg((qulonglong)bad).arg(bit)
                             .arg(d0(bad) ? 1 : 0).arg(got ? 1 : 0)));
    }
}

void TestLogicSnapshotLiveFill::test_multi_packet_partial_leaf()
{
    // 3 个 leaf block + 一包(65536)落到第 4 块中间; 全部按 64 对齐,
    // 因此每个包都只走 Phase 3, 尾包结束于块内非零偏移。
    const uint64_t n = kLeafBlockSamples * 3 + kPacketSamples;
    auto d0 = [](uint64_t s) { return ((s / kHalfPeriod) & 1ULL) == 0ULL; };
    auto d1 = [](uint64_t) { return false; };

    LogicSnapshot snap;
    Fixture fx(2);
    feed_capture(snap, fx, n, n, d0, d1);

    int bit = -1; bool got = false;
    const uint64_t bad = first_mismatch(snap, n, d0, d1, &bit, &got);
    if (bad != UINT64_MAX) {
        QFAIL(qPrintable(QString("首个失配样本 #%1 (bit%2, 期望 %3 实得 %4), 块内偏移 %5")
                             .arg((qulonglong)bad).arg(bit)
                             .arg(d0(bad) ? 1 : 0).arg(got ? 1 : 0)
                             .arg((qulonglong)(bad % kLeafBlockSamples))));
    }
}

void TestLogicSnapshotLiveFill::test_cross_leaf_in_single_packet()
{
    // 让数据量恰好等于一个 leaf block，再补 1000 个样本 —— 剩余样本必须从
    // "写满一个 leaf block 但尚未 advance"的状态继续写下一个块。这正是
    // 老代码 capture_ended 里 fill_n 把刚写好的尾巴清零的场景。
    const uint64_t n = kLeafBlockSamples + 1000;
    auto d0 = [](uint64_t s) { return ((s / kHalfPeriod) & 1ULL) == 0ULL; };
    auto d1 = [](uint64_t) { return false; };

    std::vector<uint8_t> data = build_packet(0, n, d0, d1);
    LogicSnapshot snap;
    Fixture fx(2);
    sr_datafeed_logic l{};
    l.length = data.size();
    l.unitsize = 1;
    l.format = 0;
    l.data = data.data();
    snap.first_payload(l, n, &fx.nodes[0], true);
    snap.capture_ended();

    int bit = -1;
    bool got = false;
    const uint64_t bad = first_mismatch(snap, n, d0, d1, &bit, &got);
    if (bad != UINT64_MAX) {
        QFAIL(qPrintable(QString("首个失配 #%1 (bit%2, 期望 %3 实得 %4), "
                                 "n=%5, 块内偏移 %6")
                             .arg((qulonglong)bad).arg(bit)
                             .arg(d0(bad) ? 1 : 0).arg(got ? 1 : 0)
                             .arg((qulonglong)n)
                             .arg((qulonglong)(bad % kLeafBlockSamples))));
    }
}

// v1.6.8 现场 bug 的最小回归：
// CH32H417 工作在 16 通道模式时，设备每样本发 2 字节（sample_width=0x10）。
// 但只启用 D0/D1 时 _channel_num=2，旧的异步队列用 ceil(2/8)=1 覆写了驱动
// 上报的 unitsize，于是每 2 字节被当成 2 个样本 -> 存成 0x55 交替、样本数翻倍。
// 本用例断言：unitsize 必须取自设备上报值，且回读逐样本等于源信号。
void TestLogicSnapshotLiveFill::test_unitsize_from_device_not_enabled_channels()
{
    // 设备格式：每样本 2 字节，D0=bit0, D1=bit1（物理通道号决定位位置）。
    const uint64_t n = 400000;   // 远超 64 样本批与 8 样本字节边界
    auto d0 = [](uint64_t s) { return ((s / 5000) & 1ULL) == 0ULL; };

    std::vector<uint8_t> pkt(n * 2, 0);
    for (uint64_t s = 0; s < n; ++s) {
        pkt[s * 2 + 0] = d0(s) ? 0xFF : 0x00;   // 16 位模式：低字节全 1/全 0
        pkt[s * 2 + 1] = 0x00;                  // 高字节（D8..D15 未接）
    }

    LogicSnapshot snap;
    Fixture fx(2);
    sr_datafeed_logic l{};
    l.length = pkt.size();
    l.unitsize = 2;          // <-- 设备真实上报值（关键）
    l.format = 0;
    l.data = pkt.data();

    snap.first_payload(l, n, &fx.nodes[0], true);
    snap.capture_ended();

    // 样本数不得翻倍
    QCOMPARE(static_cast<qulonglong>(snap.committed_sample_count()),
             static_cast<qulonglong>(n));

    // 逐样本回读必须等于源信号（若按 unitsize=1 解包，会出现 1,0,1,0 交替）
    for (uint64_t s = 0; s < n; ++s) {
        const bool got = snap.get_sample(s, 0) != 0;
        if (got != d0(s)) {
            QFAIL(qPrintable(QString("样本 #%1: 期望 %2 实得 %3 "
                                     "(unitsize 被错误重算为 1？)")
                                 .arg((qulonglong)s)
                                 .arg(d0(s) ? 1 : 0).arg(got ? 1 : 0)));
        }
    }
}

// unitsize=2 且按设备节奏分包、末包停在非 64 对齐位置：
// 覆盖 _byte_fraction 残余路径 + 每个 u64 只装 4 个样本的字节展开。
void TestLogicSnapshotLiveFill::test_unitsize2_multi_packet_unaligned_tail()
{
    const uint64_t total = 3 * kPacketSamples + 7;   // 末包 7 样本，非 64 对齐
    auto d0 = [](uint64_t s) { return ((s / 37) & 1ULL) == 0ULL; };
    auto d1 = [](uint64_t s) { return ((s / 53) & 1ULL) == 0ULL; };

    LogicSnapshot snap;
    Fixture fx(2);

    bool first = true;
    for (uint64_t pos = 0; pos < total; pos += kPacketSamples) {
        const uint64_t n = std::min(kPacketSamples, total - pos);
        std::vector<uint8_t> pkt(n * 2, 0);
        for (uint64_t i = 0; i < n; ++i) {
            const uint64_t s = pos + i;
            uint8_t v = 0;
            if (d0(s)) v |= 0x01;
            if (d1(s)) v |= 0x02;
            pkt[i * 2 + 0] = v;
            pkt[i * 2 + 1] = 0x00;
        }

        sr_datafeed_logic l{};
        l.length = pkt.size();
        l.unitsize = 2;
        l.format = 0;
        l.data = pkt.data();

        if (first) {
            snap.first_payload(l, total, &fx.nodes[0], true);
            first = false;
        } else {
            snap.append_payload(l);
        }
    }
    snap.capture_ended();

    QCOMPARE(static_cast<qulonglong>(snap.committed_sample_count()),
             static_cast<qulonglong>(total));
    for (uint64_t s = 0; s < total; ++s) {
        QVERIFY2((snap.get_sample(s, 0) != 0) == d0(s),
                 qPrintable(QString("D0 样本 #%1 不符").arg((qulonglong)s)));
        QVERIFY2((snap.get_sample(s, 1) != 0) == d1(s),
                 qPrintable(QString("D1 样本 #%1 不符").arg((qulonglong)s)));
    }
}

// 非连续物理通道 D0 + D9（unitsize=2）：位位置必须按物理通道号，
// 而不是按启用顺序。若实现退回“启用序号”取位，D9 会读到 bit1。
void TestLogicSnapshotLiveFill::test_noncontiguous_channels_use_physical_index()
{
    const uint64_t n = 20000;
    auto d0 = [](uint64_t s) { return ((s / 11) & 1ULL) == 0ULL; };
    auto d9 = [](uint64_t s) { return ((s / 29) & 1ULL) != 0ULL; };

    std::vector<uint8_t> pkt(n * 2, 0);
    for (uint64_t s = 0; s < n; ++s) {
        uint8_t lo = d0(s) ? 0x01 : 0x00;             // D0 = bit0
        uint8_t hi = d9(s) ? 0x02 : 0x00;             // D9 = bit1 of byte 1
        pkt[s * 2 + 0] = lo;
        pkt[s * 2 + 1] = hi;
    }

    LogicSnapshot snap;
    Fixture fx(std::vector<int>{0, 9}, {});

    sr_datafeed_logic l{};
    l.length = pkt.size();
    l.unitsize = 2;
    l.format = 0;
    l.data = pkt.data();

    snap.first_payload(l, n, &fx.nodes[0], true);
    snap.capture_ended();

    QCOMPARE(static_cast<qulonglong>(snap.committed_sample_count()),
             static_cast<qulonglong>(n));
    // get_sample 的 sig_index 是“物理通道号”（内部经 get_ch_order 映射到启用
    // 序号），所以这里按 D0 / D9 的物理号取，与驱动按物理号比特的语义一致。
    for (uint64_t s = 0; s < n; ++s) {
        QVERIFY2((snap.get_sample(s, 0) != 0) == d0(s),
                 qPrintable(QString("D0 样本 #%1 不符").arg((qulonglong)s)));
        QVERIFY2((snap.get_sample(s, 9) != 0) == d9(s),
                 qPrintable(QString("D9 样本 #%1 不符：按启用序号取位会读到 D1")
                                .arg((qulonglong)s)));
    }
}

// 单通道 + unitsize=1（8 通道模式）：旧推导 ceil(1/8)=1 恰好正确，
// 这里锁定“少通道也不能把样本数算错”。
void TestLogicSnapshotLiveFill::test_single_channel_unitsize1()
{
    const uint64_t total = kPacketSamples + 3;   // 非对齐尾巴
    auto d0 = [](uint64_t s) { return ((s / 7) & 1ULL) == 0ULL; };

    LogicSnapshot snap;
    Fixture fx(1);

    bool first = true;
    for (uint64_t pos = 0; pos < total; pos += kPacketSamples) {
        const uint64_t n = std::min(kPacketSamples, total - pos);
        std::vector<uint8_t> pkt(n, 0);
        for (uint64_t i = 0; i < n; ++i)
            pkt[i] = d0(pos + i) ? 0x01 : 0x00;

        sr_datafeed_logic l{};
        l.length = pkt.size();
        l.unitsize = 1;
        l.format = 0;
        l.data = pkt.data();

        if (first) {
            snap.first_payload(l, total, &fx.nodes[0], true);
            first = false;
        } else {
            snap.append_payload(l);
        }
    }
    snap.capture_ended();

    QCOMPARE(static_cast<qulonglong>(snap.committed_sample_count()),
             static_cast<qulonglong>(total));
    for (uint64_t s = 0; s < total; ++s)
        QVERIFY2((snap.get_sample(s, 0) != 0) == d0(s),
                 qPrintable(QString("样本 #%1 不符").arg((qulonglong)s)));
}

QTEST_MAIN(TestLogicSnapshotLiveFill)
#include "test_logic_snapshot_live_fill.moc"