/*
 * test_signal_model.cpp — QTest unit tests for pv::data::SignalModel and
 *                         pv::data::SignalConfigStore.
 *
 * Coverage:
 *   - SignalModel field set/get round-trips (index/name/type/enabled/color/
 *     vdiv/coupling/vfactor/map_default/trig_type/trig_value/vertical_offset/
 *     zero_offset/hw_offset/glitch_filter_enabled/glitch_filter_width/
 *     signal_invert_enabled) using real SR_CHANNEL_* constants.
 *   - Snapshot association (shared_ptr identity + nullptr reset).
 *   - Device write-back path via MockDeviceConfigPort (set_probe_enabled /
 *     set_probe_offset / set_probe_factor / set_trigger_value / commit_trig /
 *     commit_to_device) asserting the exact IDeviceConfigPort calls
 *     (set_config_bool / set_config_uint16 / set_config_uint64 /
 *     set_config_int32) with correct keys and arguments.
 *   - SignalConfigStore save / JSON serialization round-trip / apply /
 *     apply_pending with a fake device port (get_channels stubbed).
 *
 * The fake IDeviceConfigPort lives in this file — the interface header
 * explicitly documents that a ~30-line fake drives data-layer unit tests
 * without any real device connection.
 */

#include <QtTest>
#include <QJsonArray>
#include <QJsonObject>
#include <QSignalSpy>
#include <QString>

// ---- Standard library headers (before any macro tricks) ----
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <libsigrok/libsigrok.h>

// ---- xlog stub: signalmodel.cpp / signalconfigstore.cpp include log.h ----
#include "log/xlog.h"
xlog_writer *pxv_log = nullptr;
extern "C" {
int xlog_err(xlog_writer *, const char *, ...) { return 0; }
int xlog_warn(xlog_writer *, const char *, ...) { return 0; }
int xlog_info(xlog_writer *, const char *, ...) { return 0; }
int xlog_dbg(xlog_writer *, const char *, ...) { return 0; }
int xlog_detail(xlog_writer *, const char *, ...) { return 0; }
}

#include "pv/base/pxvdef.h"
#include "pv/data/idevice_config_port.h"
#include "pv/data/model/signalconfigstore.h"
#include "pv/data/model/signalmodel.h"
#include "pv/data/snapshot/snapshot.h"

using pv::data::ChannelConfig;
using pv::data::ChannelLayoutState;
using pv::data::IDeviceConfigPort;
using pv::data::SignalConfig;
using pv::data::SignalConfigStore;
using pv::data::SignalModel;
using pv::data::Snapshot;

// ---------------------------------------------------------------------------
// Minimal concrete Snapshot subclass (Snapshot is abstract).
// ---------------------------------------------------------------------------
class TestSnapshot : public Snapshot {
public:
    TestSnapshot() : Snapshot(1, 0, 1) {}
    void clear() override {}
    void init() override {}
    bool has_data(int) override { return false; }
    int get_block_num() override { return 0; }
    uint64_t get_block_size(int) override { return 0; }
};

// ---------------------------------------------------------------------------
// MockDeviceConfigPort — fake pv::data::IDeviceConfigPort.
//
// Records every call; returns configurable stub values. get_channels() can
// return nullptr (default) or an injected GSList of sr_channel for tests that
// need the real save/apply iteration path. Channel names must be nullptr or
// string literals (read-only) — apply_signal_config() writes names back via
// g_strdup, so tests that run apply keep the names empty to avoid ownership
// surprises in the mock.
// ---------------------------------------------------------------------------
class MockDeviceConfigPort : public IDeviceConfigPort {
public:
    // ---- Configurable stub values ----
    bool have_instance_val = true;
    int work_mode_val = LOGIC;
    bool is_demo_val = false;
    QString demo_operation_mode_val;
    QString operation_mode_val;
    QString channel_mode_val;

    // ---- Injected device channels (owned by the mock) ----
    std::vector<sr_channel> channels;
    std::vector<GSList> nodes;

    // ---- Recorded calls ----
    int set_work_mode_calls = 0;
    std::vector<int> set_work_mode_values;
    std::vector<std::tuple<int, bool, const sr_channel *>> set_config_bool_calls;
    std::vector<std::tuple<int, int, const sr_channel *>> set_config_int32_calls;
    std::vector<std::tuple<int, int, const sr_channel *>> set_config_uint16_calls;
    std::vector<std::tuple<int, uint64_t, const sr_channel *>> set_config_uint64_calls;
    std::vector<std::tuple<int, std::string, const sr_channel *>> set_config_string_calls;
    std::vector<std::pair<const sr_channel *, bool>> enable_probe_calls;

    void set_channels(std::vector<sr_channel> chs) {
        channels = std::move(chs);
        rebuild_nodes();
    }

    // ---- IDeviceConfigPort ----
    bool have_instance() const override { return have_instance_val; }
    int get_work_mode() override { return work_mode_val; }
    void set_work_mode(int mode) override {
        ++set_work_mode_calls;
        set_work_mode_values.push_back(mode);
    }
    bool is_demo() const override { return is_demo_val; }
    QString get_demo_operation_mode() override { return demo_operation_mode_val; }
    GSList *get_channels() override {
        return nodes.empty() ? nullptr : &nodes[0];
    }
    bool enable_probe(const sr_channel *probe, bool enable) override {
        enable_probe_calls.emplace_back(probe, enable);
        for (sr_channel &c : channels) {
            if (&c == probe) {
                c.enabled = enable ? TRUE : FALSE;
                break;
            }
        }
        return true;
    }
    bool get_config_string(int key, QString &value, const sr_channel *,
                           const sr_channel_group *) override {
        if (key == SR_CONF_OPERATION_MODE)
            value = operation_mode_val;
        else if (key == SR_CONF_CHANNEL_MODE)
            value = channel_mode_val;
        return true;
    }
    bool set_config_string(int key, const char *value, const sr_channel *ch,
                           const sr_channel_group *) override {
        set_config_string_calls.emplace_back(
            key, value ? std::string(value) : std::string(), ch);
        return true;
    }
    bool get_config_bool(int, bool &value, const sr_channel *,
                         const sr_channel_group *) override {
        value = true;
        return true;
    }
    bool set_config_bool(int key, bool value, const sr_channel *ch,
                         const sr_channel_group *) override {
        set_config_bool_calls.emplace_back(key, value, ch);
        return true;
    }
    bool set_config_uint16(int key, int value, const sr_channel *ch,
                           const sr_channel_group *) override {
        set_config_uint16_calls.emplace_back(key, value, ch);
        return true;
    }
    bool set_config_int32(int key, int value, const sr_channel *ch,
                          const sr_channel_group *) override {
        set_config_int32_calls.emplace_back(key, value, ch);
        return true;
    }
    bool set_config_uint64(int key, uint64_t value, const sr_channel *ch,
                           const sr_channel_group *) override {
        set_config_uint64_calls.emplace_back(key, value, ch);
        return true;
    }

private:
    void rebuild_nodes() {
        nodes.resize(channels.size());
        for (size_t i = 0; i < channels.size(); ++i) {
            nodes[i].data = &channels[i];
            nodes[i].next = (i + 1 < channels.size()) ? &nodes[i + 1] : nullptr;
        }
    }
};

// ---------------------------------------------------------------------------
// Test class
// ---------------------------------------------------------------------------
class TestSignalModel : public QObject {
    Q_OBJECT
private slots:
    // ---- SignalModel ----
    void Defaults();
    void SetGetRoundTrip();
    void TypeUsesSrChannelConstants();
    void SnapshotAssociation();
    void SignalsEmitted();
    void SetProbeEnabledWritesDevice();
    void SetProbeOffsetWritesDevice();
    void SetProbeFactorWritesDevice();
    void SetTriggerValueWritesDevice();
    void CommitTrig();
    void SettersTargetSrChannelDevice();
    void CommitToDeviceSyncsAll();
    void HeadlessNoDeviceNoCrash();
    void NoDeviceInstanceSkipsWrites();
    // ---- SignalModel <-> sr_channel two-way sync (P4 safety net) ----
    void SetEnabledWritesSrChannel();
    void SetNameWritesSrChannelAndFreesOld();
    void SetNameClampsOverlongName();
    void StaleSrChannelIsDetachedNotWritten();
    void SetTypeWritesSrChannel();
    void CommitToDeviceSyncsType();
    void SettersWithoutSrChannelAreNoOps();
    // ---- SignalConfigStore ----
    void SavePrefersModelNameOverProbeName();
    void SaveWithModelsSetsValid();
    void MixedTypeSameIndexKeepsSeparateLayout();
    void JsonHasChannelKeyFields();
    void JsonRoundTripPreservesChannels();
    void ApplySignalConfigWritesDevice();
    void ApplyPendingConfig();
    void ApplyWithNoInstanceIsNoOp();
};

// ===========================================================================
// SignalModel tests
// ===========================================================================
void TestSignalModel::Defaults() {
    SignalModel m;
    QCOMPARE(m.index(), 0);
    QCOMPARE(QString::fromStdString(m.name()), QString());
    QCOMPARE(m.type(), (int)SR_CHANNEL_LOGIC);
    QVERIFY(!m.enabled());
    QCOMPARE(QString::fromStdString(m.color()), QString());
    QCOMPARE(m.vdiv_mv(), 0.0);
    QCOMPARE(m.coupling(), 0);
    QCOMPARE(m.vfactor(), 1.0);
    QVERIFY(m.map_default());
    QCOMPARE(m.trig_type(), (int)SignalModel::NONTRIG);
    QCOMPARE(m.trig_value(), 0.0);
    QCOMPARE(m.vertical_offset(), 0.0);
    QCOMPARE(m.zero_offset(), 0.0);
    QCOMPARE(m.hw_offset(), 0.0);
    QVERIFY(!m.glitch_filter_enabled());
    QCOMPARE(m.glitch_filter_width(), 0);
    QVERIFY(!m.signal_invert_enabled());
    QVERIFY(!m.snapshot());
    QVERIFY(m.sr_channel_handle() == nullptr);
}

void TestSignalModel::SetGetRoundTrip() {
    SignalModel m;
    m.set_index(3);
    m.set_name("CH3");
    m.set_type(SR_CHANNEL_ANALOG);
    m.set_enabled(true);
    m.set_color("#112233");
    m.set_vdiv_mv(0.5);
    m.set_coupling(2);
    m.set_vfactor(10.0);
    m.set_map_default(false);
    m.set_trig_type(SignalModel::POSTRIG);
    m.set_trig_value(1.5);
    m.set_vertical_offset(4.0);
    m.set_zero_offset(5.0);
    m.set_hw_offset(6.0);
    m.set_glitch_filter_enabled(true);
    m.set_glitch_filter_width(7);
    m.set_signal_invert_enabled(true);

    QCOMPARE(m.index(), 3);
    QCOMPARE(QString::fromStdString(m.name()), QStringLiteral("CH3"));
    QCOMPARE(m.type(), (int)SR_CHANNEL_ANALOG);
    QVERIFY(m.enabled());
    QCOMPARE(QString::fromStdString(m.color()), QStringLiteral("#112233"));
    QCOMPARE(m.vdiv_mv(), 0.5);
    QCOMPARE(m.coupling(), 2);
    QCOMPARE(m.vfactor(), 10.0);
    QVERIFY(!m.map_default());
    QCOMPARE(m.trig_type(), (int)SignalModel::POSTRIG);
    QCOMPARE(m.trig_value(), 1.5);
    QCOMPARE(m.vertical_offset(), 4.0);
    QCOMPARE(m.zero_offset(), 5.0);
    QCOMPARE(m.hw_offset(), 6.0);
    QVERIFY(m.glitch_filter_enabled());
    QCOMPARE(m.glitch_filter_width(), 7);
    QVERIFY(m.signal_invert_enabled());
}

void TestSignalModel::TypeUsesSrChannelConstants() {
    // Real upstream libsigrok channel type values (libsigrok/include/
    // libsigrok/libsigrok.h, enum sr_channeltype: LOGIC=10000, ANALOG=10001,
    // DSO=10002).
    QCOMPARE((int)SR_CHANNEL_LOGIC, 10000);
    QCOMPARE((int)SR_CHANNEL_ANALOG, 10001);
    QCOMPARE((int)SR_CHANNEL_DSO, 10002);

    SignalModel m;
    m.set_type(SR_CHANNEL_LOGIC);
    QCOMPARE(m.type(), (int)SR_CHANNEL_LOGIC);
    m.set_type(SR_CHANNEL_DSO);
    QCOMPARE(m.type(), (int)SR_CHANNEL_DSO);
    m.set_type(SR_CHANNEL_ANALOG);
    QCOMPARE(m.type(), (int)SR_CHANNEL_ANALOG);
}

void TestSignalModel::SnapshotAssociation() {
    SignalModel m;
    QVERIFY(!m.snapshot());

    auto snap = std::make_shared<TestSnapshot>();
    m.set_snapshot(snap);
    QVERIFY(m.snapshot() == snap);            // shared_ptr identity
    QVERIFY(m.snapshot().get() == snap.get());

    m.set_snapshot(nullptr);
    QVERIFY(!m.snapshot());
}

void TestSignalModel::SignalsEmitted() {
    SignalModel m;
    QSignalSpy spyAppearance(&m, &SignalModel::appearance_changed);
    QSignalSpy spyVisibility(&m, &SignalModel::visibility_changed);
    QSignalSpy spyTrig(&m, &SignalModel::trig_type_changed);

    m.set_color("#00ff00");
    QCOMPARE(spyAppearance.count(), 1);

    m.set_enabled(true);
    QCOMPARE(spyVisibility.count(), 1);

    m.set_trig_type(SignalModel::EDGTRIG);
    QCOMPARE(spyTrig.count(), 1);
    QCOMPARE(spyTrig.takeFirst().at(0).toInt(), (int)SignalModel::EDGTRIG);

    // Unchanged values must not re-emit.
    m.set_trig_type(SignalModel::EDGTRIG);
    QCOMPARE(spyTrig.count(), 0);
    spyVisibility.clear();
    spyAppearance.clear();
    m.set_enabled(true);
    QCOMPARE(spyVisibility.count(), 0);
    m.set_color("#00ff00");
    QCOMPARE(spyAppearance.count(), 0);
}

void TestSignalModel::SetProbeEnabledWritesDevice() {
    MockDeviceConfigPort mock;
    SignalModel m;
    m.set_device_config_port(&mock);
    sr_channel ch{};

    // Default _enabled=false, so the first call fires a device write.
    m.set_probe_enabled(true, &ch);
    QVERIFY(m.enabled());
    QCOMPARE((int)mock.set_config_bool_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_bool_calls[0]), (int)SR_CONF_PROBE_EN);
    QVERIFY(std::get<1>(mock.set_config_bool_calls[0]));
    QVERIFY(std::get<2>(mock.set_config_bool_calls[0]) == &ch);

    // Same value again → guarded by _enabled != enabled, no device write.
    mock.set_config_bool_calls.clear();
    m.set_probe_enabled(true, &ch);
    QCOMPARE((int)mock.set_config_bool_calls.size(), 0);
}

void TestSignalModel::SetProbeOffsetWritesDevice() {
    MockDeviceConfigPort mock;
    SignalModel m;
    m.set_device_config_port(&mock);
    sr_channel ch{};

    m.set_probe_offset(123, &ch);
    QCOMPARE((int)mock.set_config_uint16_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_uint16_calls[0]),
             (int)SR_CONF_PROBE_OFFSET);
    QCOMPARE(std::get<1>(mock.set_config_uint16_calls[0]), 123);
    QVERIFY(std::get<2>(mock.set_config_uint16_calls[0]) == &ch);
}

void TestSignalModel::SetProbeFactorWritesDevice() {
    MockDeviceConfigPort mock;
    SignalModel m;
    m.set_device_config_port(&mock);
    sr_channel ch{};

    m.set_probe_factor(1000ULL, &ch);
    QCOMPARE((int)mock.set_config_uint64_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_uint64_calls[0]),
             (int)SR_CONF_PROBE_FACTOR);
    QCOMPARE(std::get<1>(mock.set_config_uint64_calls[0]), 1000ULL);
    QVERIFY(std::get<2>(mock.set_config_uint64_calls[0]) == &ch);
}

void TestSignalModel::SetTriggerValueWritesDevice() {
    MockDeviceConfigPort mock;
    SignalModel m;
    m.set_device_config_port(&mock);
    sr_channel ch{};

    m.set_trigger_value(2.0, &ch);
    QCOMPARE(m.trig_value(), 2.0);
    QCOMPARE((int)mock.set_config_int32_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_int32_calls[0]),
             (int)SR_CONF_TRIGGER_VALUE);
    QCOMPARE(std::get<1>(mock.set_config_int32_calls[0]), 2);
    QVERIFY(std::get<2>(mock.set_config_int32_calls[0]) == &ch);
}

void TestSignalModel::CommitTrig() {
    SignalModel m;
    m.set_trig_type(SignalModel::NONTRIG);
    QVERIFY(!m.commit_trig());
    m.set_trig_type(SignalModel::POSTRIG);
    QVERIFY(m.commit_trig());
}

void TestSignalModel::SettersTargetSrChannelDevice() {
    MockDeviceConfigPort mock;
    SignalModel m;
    m.set_device_config_port(&mock);
    sr_channel ch{};
    m.set_sr_channel(&ch);

    m.set_coupling(2);
    m.set_vfactor(10.0);
    m.set_map_default(false);
    m.set_zero_offset(5.0);
    m.set_hw_offset(6.0);

    // set_coupling → set_config_int32(SR_CONF_PROBE_COUPLING, 2, &ch)
    QCOMPARE((int)mock.set_config_int32_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_int32_calls[0]),
             (int)SR_CONF_PROBE_COUPLING);
    QCOMPARE(std::get<1>(mock.set_config_int32_calls[0]), 2);
    QVERIFY(std::get<2>(mock.set_config_int32_calls[0]) == &ch);

    // set_vfactor → set_config_uint64(SR_CONF_PROBE_FACTOR, 10, &ch)
    QCOMPARE((int)mock.set_config_uint64_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_uint64_calls[0]),
             (int)SR_CONF_PROBE_FACTOR);
    QCOMPARE(std::get<1>(mock.set_config_uint64_calls[0]), 10ULL);
    QVERIFY(std::get<2>(mock.set_config_uint64_calls[0]) == &ch);

    // set_map_default → set_config_bool(SR_CONF_PROBE_MAP_DEFAULT, false, &ch)
    QCOMPARE((int)mock.set_config_bool_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_bool_calls[0]),
             (int)SR_CONF_PROBE_MAP_DEFAULT);
    QVERIFY(!std::get<1>(mock.set_config_bool_calls[0]));
    QVERIFY(std::get<2>(mock.set_config_bool_calls[0]) == &ch);

    // set_zero_offset → set_config_uint16(SR_CONF_PROBE_OFFSET, 5, &ch)
    // set_hw_offset    → set_config_uint16(SR_CONF_PROBE_HW_OFFSET, 6, &ch)
    QCOMPARE((int)mock.set_config_uint16_calls.size(), 2);
    QCOMPARE(std::get<0>(mock.set_config_uint16_calls[0]),
             (int)SR_CONF_PROBE_OFFSET);
    QCOMPARE(std::get<1>(mock.set_config_uint16_calls[0]), 5);
    QCOMPARE(std::get<0>(mock.set_config_uint16_calls[1]),
             (int)SR_CONF_PROBE_HW_OFFSET);
    QCOMPARE(std::get<1>(mock.set_config_uint16_calls[1]), 6);

    // Model fields updated alongside the device writes.
    QCOMPARE(m.coupling(), 2);
    QCOMPARE(m.vfactor(), 10.0);
    QVERIFY(!m.map_default());
    QCOMPARE(m.zero_offset(), 5.0);
    QCOMPARE(m.hw_offset(), 6.0);
}

void TestSignalModel::CommitToDeviceSyncsAll() {
    MockDeviceConfigPort mock;
    SignalModel m;
    sr_channel ch{};
    m.set_sr_channel(&ch);
    m.set_device_config_port(&mock);

    m.set_name("D0");
    m.set_enabled(true);
    m.set_vfactor(10.0);
    m.set_zero_offset(5.0);
    m.set_hw_offset(6.0);
    m.set_map_default(false);

    // Clear the setter-driven calls; assert only commit_to_device output.
    mock.set_config_bool_calls.clear();
    mock.set_config_uint16_calls.clear();
    mock.set_config_uint64_calls.clear();

    m.commit_to_device();

    // Direct sr_channel struct fields synced by commit_to_device.
    QCOMPARE(ch.enabled, (gboolean)TRUE);
    QVERIFY(ch.name != nullptr);
    QCOMPARE(std::string(ch.name), std::string("D0"));

    // commit_to_device → 5 device writes:
    //   set_config_bool   (PROBE_EN, PROBE_MAP_DEFAULT)
    //   set_config_uint64 (PROBE_FACTOR)
    //   set_config_uint16 (PROBE_OFFSET, PROBE_HW_OFFSET)
    QCOMPARE((int)mock.set_config_bool_calls.size(), 2);
    QCOMPARE((int)mock.set_config_uint64_calls.size(), 1);
    QCOMPARE((int)mock.set_config_uint16_calls.size(), 2);

    QCOMPARE(std::get<0>(mock.set_config_bool_calls[0]),
             (int)SR_CONF_PROBE_EN);
    QVERIFY(std::get<1>(mock.set_config_bool_calls[0]));
    QVERIFY(std::get<2>(mock.set_config_bool_calls[0]) == &ch);
    QCOMPARE(std::get<0>(mock.set_config_bool_calls[1]),
             (int)SR_CONF_PROBE_MAP_DEFAULT);
    QVERIFY(!std::get<1>(mock.set_config_bool_calls[1]));

    QCOMPARE(std::get<0>(mock.set_config_uint64_calls[0]),
             (int)SR_CONF_PROBE_FACTOR);
    QCOMPARE(std::get<1>(mock.set_config_uint64_calls[0]), 10ULL);

    QCOMPARE(std::get<0>(mock.set_config_uint16_calls[0]),
             (int)SR_CONF_PROBE_OFFSET);
    QCOMPARE(std::get<1>(mock.set_config_uint16_calls[0]), 5);
    QCOMPARE(std::get<0>(mock.set_config_uint16_calls[1]),
             (int)SR_CONF_PROBE_HW_OFFSET);
    QCOMPARE(std::get<1>(mock.set_config_uint16_calls[1]), 6);

    g_free(ch.name);   // free the g_strdup'd name from commit_to_device
    ch.name = nullptr;
}

// ===========================================================================
// SignalModel <-> sr_channel two-way sync (P4–P6 safety net)
//
// SignalModel is the source of truth for channel labels, but libsigrok still
// reads the mirrored struct fields directly:
//   - session.c:785  — capture start fails outright if no ch->enabled is set
//   - device.c:154   — sr_dev_channel_enable writes ch->enabled, then calls
//                      into the driver with SR_CHANNEL_SET_ENABLED
//   - session_driver.c:137/286/380/842/872/901 — dispatch the LOGIC/ANALOG/DSO
//                      data feeds by ch->type
//   - soft-trigger.c:37, device.c:192/217 — filter/compare channels by type
// These tests pin the write-back contract so the P4–P6 migration (which moves
// every reader over to SignalModel) cannot silently desynchronise the two
// sides.
// ===========================================================================
void TestSignalModel::SetEnabledWritesSrChannel() {
    SignalModel m;
    sr_channel ch{};
    ch.enabled = FALSE;
    m.set_sr_channel(&ch);

    m.set_enabled(true);
    QCOMPARE(ch.enabled, (gboolean)TRUE);
    QVERIFY(m.enabled());

    m.set_enabled(false);
    QCOMPARE(ch.enabled, (gboolean)FALSE);
    QVERIFY(!m.enabled());
}

void TestSignalModel::SetNameWritesSrChannelAndFreesOld() {
    SignalModel m;
    sr_channel ch{};
    // Owned the way libsigrok owns it: a g_strdup'd buffer, not a literal.
    ch.name = g_strdup("D0");
    m.set_sr_channel(&ch);

    // Rename twice. Each call must g_free the previous buffer before
    // installing the new one — overwriting probe->name without freeing leaks
    // one g_strdup per rename (the bug fixed in signalconfigstore.cpp /
    // signalmodel.cpp).
    m.set_name("SCL");
    QVERIFY(ch.name != nullptr);
    QCOMPARE(std::string(ch.name), std::string("SCL"));

    m.set_name("SDA");
    QVERIFY(ch.name != nullptr);
    QCOMPARE(std::string(ch.name), std::string("SDA"));
    QCOMPARE(QString::fromStdString(m.name()), QString("SDA"));

    // Re-setting the same name is a no-op — guarded by `if (_name != name)`,
    // so the pointer must not be churned (which would break any observer
    // holding the old buffer).
    const char *before = ch.name;
    m.set_name("SDA");
    QVERIFY(ch.name == before);

    g_free(ch.name);
    ch.name = nullptr;
}

void TestSignalModel::SetNameClampsOverlongName() {
    SignalModel m;
    sr_channel ch{};
    ch.name = g_strdup("D0");
    m.set_sr_channel(&ch);

    // A name longer than the cap must be truncated rather than stored whole:
    // the save path formats it into a fixed-size buffer (storesession.cpp
    // meta_gen), so an unbounded name is a stack-overflow hazard.
    const std::string overlong(SignalModel::kMaxNameLength + 64, 'x');
    m.set_name(overlong);
    QCOMPARE(int(m.name().size()), int(SignalModel::kMaxNameLength));
    QVERIFY(ch.name != nullptr);
    QCOMPARE(int(std::string(ch.name).size()), int(SignalModel::kMaxNameLength));

    // Clamping must not defeat the change guard: the same over-long input
    // clamps to the same value, so the sr_channel buffer is not churned.
    const char *before = ch.name;
    m.set_name(overlong);
    QVERIFY(ch.name == before);

    // A name exactly at the cap passes through untouched.
    const std::string exact(SignalModel::kMaxNameLength, 'y');
    m.set_name(exact);
    QCOMPARE(QString::fromStdString(m.name()), QString::fromStdString(exact));
    QCOMPARE(std::string(ch.name), exact);

    g_free(ch.name);
    ch.name = nullptr;
}

void TestSignalModel::StaleSrChannelIsDetachedNotWritten() {
    MockDeviceConfigPort mock;
    sr_channel live{};
    live.index = 0;
    live.type = SR_CHANNEL_LOGIC;
    mock.set_channels({live});

    // Simulates a model surviving a driver channel rebuild: the pointer it
    // holds was freed by the driver and is no longer in get_channels().
    sr_channel stale{};
    stale.index = 0;
    stale.type = SR_CHANNEL_LOGIC;
    stale.enabled = FALSE;

    SignalModel m;
    m.set_device_config_port(&mock);
    m.set_sr_channel(&stale);

    m.set_name("SCL");
    m.set_enabled(true);
    m.set_type(SR_CHANNEL_ANALOG);
    m.commit_to_device();

    QCOMPARE(QString::fromStdString(m.name()), QString("SCL"));
    QVERIFY(m.enabled());
    QCOMPARE(m.type(), (int)SR_CHANNEL_ANALOG);
    // Stale struct must be left untouched (freeing/writing it would be UAF).
    QVERIFY(stale.name == nullptr);
    QCOMPARE(stale.enabled, (gboolean)FALSE);
    QCOMPARE(stale.type, (int)SR_CHANNEL_LOGIC);
    QCOMPARE((int)mock.set_config_bool_calls.size(), 0);
    QCOMPARE((int)mock.set_config_uint64_calls.size(), 0);
    QCOMPARE((int)mock.set_config_uint16_calls.size(), 0);
}

void TestSignalModel::SetTypeWritesSrChannel() {
    SignalModel m;
    sr_channel ch{};
    ch.type = SR_CHANNEL_LOGIC;
    m.set_sr_channel(&ch);

    // Regression: set_type() used to update only the model field, so libsigrok
    // kept classifying the channel with its old type and routed its data to
    // the wrong feed.
    m.set_type(SR_CHANNEL_ANALOG);
    QCOMPARE(m.type(), (int)SR_CHANNEL_ANALOG);
    QCOMPARE(ch.type, (int)SR_CHANNEL_ANALOG);

    m.set_type(SR_CHANNEL_DSO);
    QCOMPARE(m.type(), (int)SR_CHANNEL_DSO);
    QCOMPARE(ch.type, (int)SR_CHANNEL_DSO);
}

void TestSignalModel::CommitToDeviceSyncsType() {
    SignalModel m;
    sr_channel ch{};
    ch.type = SR_CHANNEL_LOGIC;
    m.set_sr_channel(&ch);
    m.set_type(SR_CHANNEL_ANALOG);

    // Simulate a struct drifting out of sync (e.g. a device switch rebuilt
    // the channel list, or an older code path wrote it directly).
    // commit_to_device() is the "push everything back" entry point, so it
    // must repair type as well as name/enabled — and it does so before the
    // have_instance() early-out, so this holds without a device port.
    ch.type = SR_CHANNEL_LOGIC;
    m.commit_to_device();

    QCOMPARE(ch.type, (int)SR_CHANNEL_ANALOG);
    QVERIFY(ch.name != nullptr);

    g_free(ch.name);
    ch.name = nullptr;
}

void TestSignalModel::SettersWithoutSrChannelAreNoOps() {
    // Headless: no sr_channel bound. Every mirroring setter and
    // commit_to_device() must skip the write-back without dereferencing
    // nullptr.
    SignalModel m;
    m.set_name("D0");
    m.set_enabled(true);
    m.set_type(SR_CHANNEL_ANALOG);
    m.commit_to_device();

    QCOMPARE(QString::fromStdString(m.name()), QString("D0"));
    QVERIFY(m.enabled());
    QCOMPARE(m.type(), (int)SR_CHANNEL_ANALOG);
}

void TestSignalModel::HeadlessNoDeviceNoCrash() {
    // No device port, no sr_channel — every setter must be a safe no-op.
    SignalModel m;
    m.set_probe_enabled(true);
    m.set_probe_offset(1);
    m.set_probe_factor(2);
    m.set_trigger_value(3.0);
    m.commit_trig();
    m.commit_to_device();
    m.set_coupling(1);
    m.set_vfactor(2.0);
    m.set_map_default(false);
    m.set_zero_offset(4.0);
    m.set_hw_offset(5.0);
    m.set_name("x");   // no _sr_channel → no g_strdup
    m.set_snapshot(std::make_shared<TestSnapshot>());

    QVERIFY(m.enabled());
    QCOMPARE(m.trig_value(), 3.0);
    QVERIFY(m.snapshot());
}

void TestSignalModel::NoDeviceInstanceSkipsWrites() {
    MockDeviceConfigPort mock;
    mock.have_instance_val = false;
    SignalModel m;
    m.set_device_config_port(&mock);
    sr_channel ch{};
    m.set_sr_channel(&ch);

    m.set_probe_enabled(true, &ch);
    m.set_probe_offset(1, &ch);
    m.set_probe_factor(2, &ch);
    m.set_trigger_value(3.0, &ch);
    m.commit_to_device();

    QCOMPARE((int)mock.set_config_bool_calls.size(), 0);
    QCOMPARE((int)mock.set_config_uint16_calls.size(), 0);
    QCOMPARE((int)mock.set_config_uint64_calls.size(), 0);
    QCOMPARE((int)mock.set_config_int32_calls.size(), 0);

    // The device is gone, so the sr_channel may already have been freed by the
    // driver. commit_to_device must detach it and skip every write, including
    // the direct struct mirror, instead of risking a use-after-free.
    QCOMPARE(ch.enabled, (gboolean)FALSE);
    QVERIFY(ch.name == nullptr);
}

// ===========================================================================
// SignalConfigStore tests
// ===========================================================================
void TestSignalModel::SavePrefersModelNameOverProbeName() {
    // SignalModel is the source of truth for the user-editable channel label:
    // a channel renamed in the UI must keep its custom name across a
    // save/restore cycle even though sr_channel->name still holds the
    // device-provided default. sr_channel->name is only the fallback.
    MockDeviceConfigPort mock;
    std::vector<sr_channel> chs;

    sr_channel c0{};
    c0.index = 0;
    c0.type = SR_CHANNEL_LOGIC;
    c0.enabled = TRUE;
    c0.name = const_cast<char *>("D0");   // device default
    chs.push_back(c0);

    sr_channel c1{};
    c1.index = 1;
    c1.type = SR_CHANNEL_LOGIC;
    c1.enabled = TRUE;
    c1.name = const_cast<char *>("D1");   // no model override -> fallback
    chs.push_back(c1);

    mock.set_channels(std::move(chs));

    SignalConfigStore store(&mock);

    auto m0 = std::make_shared<SignalModel>();
    m0->set_index(0);
    m0->set_name("SCL");       // user rename, must win over probe->name "D0"

    auto m1 = std::make_shared<SignalModel>();
    m1->set_index(1);
    m1->set_name("");          // empty -> fall back to probe->name "D1"

    store.save_signal_config({m0, m1}, {}, {});
    QVERIFY(store.has_signal_config());

    const SignalConfig &cfg = store.get_signal_config();
    QCOMPARE((int)cfg.channels.size(), 2);
    QCOMPARE(QString::fromStdString(cfg.channels[0].name), QString("SCL"));
    QCOMPARE(QString::fromStdString(cfg.channels[1].name), QString("D1"));
}

void TestSignalModel::SaveWithModelsSetsValid() {
    MockDeviceConfigPort mock;
    std::vector<sr_channel> chs;
    sr_channel c0{};
    c0.index = 0;
    c0.type = SR_CHANNEL_LOGIC;
    c0.enabled = TRUE;
    c0.name = const_cast<char *>("D0");
    chs.push_back(c0);
    sr_channel c1{};
    c1.index = 1;
    c1.type = SR_CHANNEL_LOGIC;
    c1.enabled = FALSE;
    c1.name = const_cast<char *>("D1");
    chs.push_back(c1);
    mock.set_channels(std::move(chs));

    SignalConfigStore store(&mock);
    QVERIFY(!store.has_signal_config());

    auto m0 = std::make_shared<SignalModel>();
    m0->set_index(0);
    m0->set_name("D0");
    m0->set_color("#FF0000");
    m0->set_trig_type(SignalModel::POSTRIG);
    m0->set_enabled(TRUE);   // init_signals mirrors sr_channel->enabled into the model
    auto m1 = std::make_shared<SignalModel>();
    m1->set_index(1);
    m1->set_name("D1");
    m1->set_color("#00FF00");
    m1->set_trig_type(SignalModel::NEGTRIG);

    std::map<pv::data::ChannelLayoutKey, pv::data::ChannelLayoutState> layout;
    const pv::data::ChannelLayoutKey logic_key{SR_CHANNEL_LOGIC, 0};
    const pv::data::ChannelLayoutKey logic_key1{SR_CHANNEL_LOGIC, 1};
    layout[logic_key] = ChannelLayoutState();
    layout[logic_key].view_index = 0;
    layout[logic_key].v_offset = 10;
    layout[logic_key].own_height = 50;
    layout[logic_key1] = ChannelLayoutState();
    layout[logic_key1].view_index = 1;
    layout[logic_key1].v_offset = 20;
    layout[logic_key1].own_height = 60;

    std::map<pv::data::ChannelLayoutKey, std::string> colours;
    colours[logic_key] = "#FF0000";
    colours[logic_key1] = "#00FF00";

    store.save_signal_config({m0, m1}, layout, colours);
    QVERIFY(store.has_signal_config());

    const SignalConfig &cfg = store.get_signal_config();
    QCOMPARE(cfg.work_mode, mock.work_mode_val);
    QCOMPARE((int)cfg.channels.size(), 2);

    const ChannelConfig &s0 = cfg.channels[0];
    QCOMPARE(s0.index, 0);
    QVERIFY(s0.enabled);
    QCOMPARE(s0.type, (int)SR_CHANNEL_LOGIC);
    QCOMPARE(QString::fromStdString(s0.name), QStringLiteral("D0"));
    QCOMPARE(QString::fromStdString(s0.colour), QStringLiteral("#FF0000"));
    QCOMPARE(s0.trig_type, (int)SignalModel::POSTRIG);
    ChannelLayoutState model_state;
    QVERIFY(store.layout_model().channel_state(logic_key, &model_state));
    QCOMPARE(model_state.view_index, 0);
    QCOMPARE(model_state.v_offset, 10);
    QCOMPARE(model_state.own_height, 50);

    const ChannelConfig &s1 = cfg.channels[1];
    QCOMPARE(s1.index, 1);
    QVERIFY(!s1.enabled);
    QCOMPARE(QString::fromStdString(s1.colour), QStringLiteral("#00FF00"));
    QCOMPARE(s1.trig_type, (int)SignalModel::NEGTRIG);
    QVERIFY(store.layout_model().channel_state(logic_key1, &model_state));
    QCOMPARE(model_state.view_index, 1);
    QCOMPARE(model_state.v_offset, 20);
    QCOMPARE(model_state.own_height, 60);
}

void TestSignalModel::MixedTypeSameIndexKeepsSeparateLayout() {
    // LOGIC ch0 and DSO ch0 coexist on mixed devices (demo 8+5). The layout
    // map used to be keyed by index alone, so the second write silently
    // overwrote the first: one of the two channels lost its view_index /
    // v_offset / own_height on every persist. Keys are now (type, index).
    MockDeviceConfigPort mock;
    std::vector<sr_channel> chs;
    sr_channel c_logic{};
    c_logic.index = 0;
    c_logic.type = SR_CHANNEL_LOGIC;
    c_logic.enabled = TRUE;
    c_logic.name = const_cast<char *>("D0");
    chs.push_back(c_logic);
    sr_channel c_dso{};
    c_dso.index = 0;
    c_dso.type = SR_CHANNEL_DSO;
    c_dso.enabled = TRUE;
    c_dso.name = const_cast<char *>("CH0");
    chs.push_back(c_dso);
    mock.set_channels(std::move(chs));

    SignalConfigStore store(&mock);

    auto m_logic = std::make_shared<SignalModel>();
    m_logic->set_index(0);
    m_logic->set_type(SR_CHANNEL_LOGIC);
    m_logic->set_name("D0");
    m_logic->set_enabled(true);
    auto m_dso = std::make_shared<SignalModel>();
    m_dso->set_index(0);
    m_dso->set_type(SR_CHANNEL_DSO);
    m_dso->set_name("CH0");
    m_dso->set_enabled(true);

    const pv::data::ChannelLayoutKey logic_key{SR_CHANNEL_LOGIC, 0};
    const pv::data::ChannelLayoutKey dso_key{SR_CHANNEL_DSO, 0};
    std::map<pv::data::ChannelLayoutKey, pv::data::ChannelLayoutState> layout;
    layout[logic_key] = ChannelLayoutState();
    layout[logic_key].view_index = 0;
    layout[logic_key].v_offset = 10;
    layout[logic_key].own_height = 50;
    layout[dso_key] = ChannelLayoutState();
    layout[dso_key].view_index = 5;
    layout[dso_key].v_offset = 70;
    layout[dso_key].own_height = 90;

    std::map<pv::data::ChannelLayoutKey, std::string> colours;
    colours[logic_key] = "#FF0000";
    colours[dso_key] = "#00FF00";

    store.save_signal_config({m_logic, m_dso}, layout, colours);
    QVERIFY(store.has_signal_config());

    const SignalConfig &cfg = store.get_signal_config();
    QCOMPARE((int)cfg.channels.size(), 2);

    // Order follows the device channel list: LOGIC first, DSO second.
    const ChannelConfig &s_logic = cfg.channels[0];
    QCOMPARE(s_logic.type, (int)SR_CHANNEL_LOGIC);
    QCOMPARE(s_logic.index, 0);
    QCOMPARE(QString::fromStdString(s_logic.colour), QStringLiteral("#FF0000"));
    ChannelLayoutState st;
    QVERIFY(store.layout_model().channel_state(logic_key, &st));
    QCOMPARE(st.view_index, 0);
    QCOMPARE(st.v_offset, 10);
    QCOMPARE(st.own_height, 50);

    const ChannelConfig &s_dso = cfg.channels[1];
    QCOMPARE(s_dso.type, (int)SR_CHANNEL_DSO);
    QCOMPARE(s_dso.index, 0);
    QCOMPARE(QString::fromStdString(s_dso.colour), QStringLiteral("#00FF00"));
    QVERIFY(store.layout_model().channel_state(dso_key, &st));
    QCOMPARE(st.view_index, 5);
    QCOMPARE(st.v_offset, 70);
    QCOMPARE(st.own_height, 90);
}

void TestSignalModel::JsonHasChannelKeyFields() {
    MockDeviceConfigPort mock;
    std::vector<sr_channel> chs;
    sr_channel c0{};
    c0.index = 0;
    c0.type = SR_CHANNEL_LOGIC;
    c0.enabled = TRUE;
    c0.name = const_cast<char *>("D0");
    chs.push_back(c0);
    mock.set_channels(std::move(chs));

    SignalConfigStore store(&mock);
    auto m0 = std::make_shared<SignalModel>();
    m0->set_index(0);
    m0->set_name("D0");
    m0->set_color("#FF0000");
    m0->set_trig_type(SignalModel::POSTRIG);
    m0->set_enabled(TRUE);   // init_signals mirrors sr_channel->enabled into the model

    std::map<pv::data::ChannelLayoutKey, std::string> colours;
    colours[{SR_CHANNEL_LOGIC, 0}] = "#FF0000";

    store.save_signal_config({m0}, {}, colours);
    QVERIFY(store.has_signal_config());

    const QJsonObject json = store.signal_config_to_json();
    QVERIFY(json.contains("work_mode"));
    QVERIFY(json.contains("operation_mode"));
    QVERIFY(json.contains("channel_mode"));
    QVERIFY(json.contains("is_demo"));
    QVERIFY(json.contains("demo_operation_mode"));
    QVERIFY(json.contains("channels"));

    const QJsonArray arr = json["channels"].toArray();
    QCOMPARE(arr.size(), 1);
    const QJsonObject c = arr[0].toObject();
    QCOMPARE(c["index"].toInt(), 0);
    QCOMPARE(c["type"].toInt(), (int)SR_CHANNEL_LOGIC);
    QVERIFY(c["enabled"].toBool());
    QCOMPARE(c["name"].toString(), QStringLiteral("D0"));
    QCOMPARE(c["colour"].toString(), QStringLiteral("#FF0000"));
    QCOMPARE(c["trig_type"].toInt(), (int)SignalModel::POSTRIG);

    // Every serialized key is emitted, even for LOGIC channels where the
    // DSO-only fields keep their struct defaults.
    QVERIFY(c.contains("vdiv"));
    QVERIFY(c.contains("coupling"));
    QVERIFY(c.contains("map_default"));
    QVERIFY(c.contains("hw_offset"));
    QVERIFY(c.contains("offset"));
    QVERIFY(c.contains("zero_offset"));
    QVERIFY(c.contains("view_index"));
    QVERIFY(c.contains("v_offset"));
    QVERIFY(c.contains("own_height"));
    QVERIFY(c.contains("vfactor"));
    QVERIFY(c.contains("trig_value"));
    QVERIFY(c.contains("map_unit"));
    QVERIFY(c.contains("map_min"));
    QVERIFY(c.contains("map_max"));
}

void TestSignalModel::JsonRoundTripPreservesChannels() {
    MockDeviceConfigPort mock;
    SignalConfigStore store(&mock);

    QJsonObject json;
    json["work_mode"] = DSO;
    json["operation_mode"] = QStringLiteral("Buffer Mode");
    json["channel_mode"] = QStringLiteral("2 Channels");
    json["is_demo"] = true;
    json["demo_operation_mode"] = QStringLiteral("Sine");

    QJsonArray arr;
    QJsonObject c0;
    c0["index"] = 0;
    c0["enabled"] = true;
    c0["vdiv"] = (qint64)1000000;
    c0["coupling"] = 1;
    c0["map_default"] = true;
    c0["hw_offset"] = 3;
    c0["offset"] = 4;
    c0["zero_offset"] = 5;
    c0["trig_type"] = 2;
    c0["view_index"] = 1;
    c0["v_offset"] = 8;
    c0["own_height"] = 40;
    c0["type"] = (int)SR_CHANNEL_DSO;
    c0["name"] = QStringLiteral("D0");
    c0["colour"] = QStringLiteral("#ABCDEF");
    c0["vfactor"] = (qint64)10;
    c0["trig_value"] = 7;
    c0["map_unit"] = QStringLiteral("V");
    c0["map_min"] = -1.0;
    c0["map_max"] = 1.0;
    arr.append(c0);
    json["channels"] = arr;

    store.signal_config_from_json(json);
    QVERIFY(store.has_signal_config());

    const SignalConfig &cfg = store.get_signal_config();
    QCOMPARE(cfg.work_mode, DSO);
    QCOMPARE(cfg.operation_mode, QStringLiteral("Buffer Mode"));
    QCOMPARE(cfg.channel_mode, QStringLiteral("2 Channels"));
    QVERIFY(cfg.is_demo);
    QCOMPARE(cfg.demo_operation_mode, QStringLiteral("Sine"));

    // get_channels() reflects the same channels as get_signal_config().
    QCOMPARE((int)store.get_channels().size(), 1);
    QCOMPARE((int)cfg.channels.size(), 1);

    const ChannelConfig &ch = cfg.channels[0];
    QCOMPARE(ch.index, 0);
    QVERIFY(ch.enabled);
    // 单位是 mV/div（.pxc 的 JSON key 仍叫 "vdiv"，本用例只验证往返一致）
    QCOMPARE((int)ch.vdiv_mv, 1000000);
    QCOMPARE(ch.coupling, 1);
    QVERIFY(ch.map_default);
    QCOMPARE((int)ch.hw_offset, 3);
    QCOMPARE((int)ch.offset, 4);
    QCOMPARE((int)ch.zero_offset, 5);
    QCOMPARE(ch.trig_type, 2);
    // 布局字段由布局模型持有（唯一权威），从 JSON 导入。
    ChannelLayoutState st;
    QVERIFY(store.layout_model().channel_state({(int)SR_CHANNEL_DSO, 0}, &st));
    QCOMPARE(st.view_index, 1);
    QCOMPARE(st.v_offset, 8);
    QCOMPARE(st.own_height, 40);
    QCOMPARE(ch.type, (int)SR_CHANNEL_DSO);
    QCOMPARE(QString::fromStdString(ch.name), QStringLiteral("D0"));
    QCOMPARE(QString::fromStdString(ch.colour), QStringLiteral("#ABCDEF"));
    QCOMPARE((int)ch.vfactor, 10);
    QCOMPARE((int)ch.trig_value, 7);
    QCOMPARE(QString::fromStdString(ch.map_unit), QStringLiteral("V"));
    QCOMPARE(ch.map_min, -1.0);
    QCOMPARE(ch.map_max, 1.0);

    // to_json round-trips the same values.
    const QJsonObject json2 = store.signal_config_to_json();
    QCOMPARE(json2["work_mode"].toInt(), DSO);
    QCOMPARE(json2["operation_mode"].toString(), QStringLiteral("Buffer Mode"));
    QCOMPARE(json2["is_demo"].toBool(), true);
    const QJsonArray arr2 = json2["channels"].toArray();
    QCOMPARE(arr2.size(), 1);
    const QJsonObject c2 = arr2[0].toObject();
    QCOMPARE(c2["index"].toInt(), 0);
    QCOMPARE(c2["name"].toString(), QStringLiteral("D0"));
    QCOMPARE(c2["colour"].toString(), QStringLiteral("#ABCDEF"));
    QCOMPARE(c2["type"].toInt(), (int)SR_CHANNEL_DSO);
    QCOMPARE(c2["vfactor"].toVariant().toULongLong(), (quint64)10);
    QCOMPARE(c2["trig_value"].toInt(), 7);
    QCOMPARE(c2["map_min"].toDouble(), -1.0);
    QCOMPARE(c2["map_max"].toDouble(), 1.0);
}

void TestSignalModel::ApplySignalConfigWritesDevice() {
    MockDeviceConfigPort mock;
    mock.operation_mode_val = QStringLiteral("Buffer Mode");
    std::vector<sr_channel> chs;
    sr_channel c0{};
    c0.index = 0;
    c0.type = SR_CHANNEL_LOGIC;
    c0.enabled = TRUE;
    c0.name = nullptr;   // keep names empty so apply() never g_strdups into them
    chs.push_back(c0);
    sr_channel c1{};
    c1.index = 1;
    c1.type = SR_CHANNEL_LOGIC;
    c1.enabled = FALSE;
    c1.name = nullptr;
    chs.push_back(c1);
    mock.set_channels(std::move(chs));

    SignalConfigStore store(&mock);
    auto m0 = std::make_shared<SignalModel>();
    m0->set_index(0);
    m0->set_enabled(TRUE);   // init_signals mirrors sr_channel->enabled into the model
    auto m1 = std::make_shared<SignalModel>();
    m1->set_index(1);
    store.save_signal_config({m0, m1});
    QVERIFY(store.has_signal_config());
    QCOMPARE(store.get_signal_config().operation_mode, QStringLiteral("Buffer Mode"));

    // Device now reports a different mode → apply must switch it back.
    mock.work_mode_val = DSO;
    store.apply_signal_config();

    QCOMPARE(mock.set_work_mode_calls, 1);
    QCOMPARE(mock.set_work_mode_values[0], LOGIC);

    // Non-empty operation_mode → written back via set_config_string.
    QCOMPARE((int)mock.set_config_string_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_string_calls[0]),
             (int)SR_CONF_OPERATION_MODE);
    QCOMPARE(std::get<1>(mock.set_config_string_calls[0]),
             std::string("Buffer Mode"));

    // Per-channel enable/disable mirrored to the device.
    QCOMPARE((int)mock.enable_probe_calls.size(), 2);
    QVERIFY(mock.enable_probe_calls[0].first == &mock.channels[0]);
    QVERIFY(mock.enable_probe_calls[0].second);
    QVERIFY(mock.enable_probe_calls[1].first == &mock.channels[1]);
    QVERIFY(!mock.enable_probe_calls[1].second);
}

void TestSignalModel::ApplyPendingConfig() {
    MockDeviceConfigPort mock;
    SignalConfigStore store(&mock);
    QVERIFY(!store.has_pending_config());

    SignalConfig cfg;
    cfg.work_mode = DSO;
    cfg.operation_mode = QStringLiteral("Buffer Mode");
    cfg.is_valid = true;
    store.set_pending_config(cfg);
    QVERIFY(store.has_pending_config());

    mock.work_mode_val = LOGIC;   // current device mode differs from pending
    store.apply_pending_config();

    QVERIFY(!store.has_pending_config());
    QVERIFY(store.has_signal_config());
    QCOMPARE(store.get_signal_config().work_mode, DSO);
    QCOMPARE(mock.set_work_mode_calls, 1);
    QCOMPARE(mock.set_work_mode_values[0], DSO);
    QCOMPARE((int)mock.set_config_string_calls.size(), 1);
    QCOMPARE(std::get<0>(mock.set_config_string_calls[0]),
             (int)SR_CONF_OPERATION_MODE);
    // No device channels injected → no enable_probe calls.
    QCOMPARE((int)mock.enable_probe_calls.size(), 0);
}

void TestSignalModel::ApplyWithNoInstanceIsNoOp() {
    MockDeviceConfigPort mock;
    mock.have_instance_val = false;
    SignalConfigStore store(&mock);
    auto m0 = std::make_shared<SignalModel>();
    m0->set_index(0);

    // save guard: have_instance() false → early return, config stays invalid.
    store.save_signal_config({m0});
    QVERIFY(!store.has_signal_config());

    store.apply_signal_config();   // guard: no valid config → no-op
    store.apply_pending_config();  // guard: no pending config → no-op

    QCOMPARE(mock.set_work_mode_calls, 0);
    QCOMPARE((int)mock.enable_probe_calls.size(), 0);
    QCOMPARE((int)mock.set_config_string_calls.size(), 0);
}

QTEST_MAIN(TestSignalModel)
#include "test_signal_model.moc"
