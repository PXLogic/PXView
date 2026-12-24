/*
 * test_popup_position.cpp — 浮窗局部坐标钳制契约
 *
 * 背景
 * ----
 * 毛刺滤波浮窗（GlitchFilterPopup）是 Qt::Popup 顶层窗口，曾用全局坐标
 * （header->mapToGlobal + QScreen::availableGeometry）做边界钳制。Windows 混合
 * DPI 下（2K 主屏 + 1080p 副屏）Qt 的屏幕几何原点与逻辑尺寸/全局坐标口径
 * 不一致，钳制算出的 Y 会变成负数，浮窗只剩底部两行贴在屏幕最上沿。
 *
 * 修复后钳制在宿主窗口（View）的局部逻辑坐标里完成，与屏幕/DPI 无关：
 * 浮窗左上角永远落在 [margin, host - margin] 内，且浮窗完整可见（宿主足够大时）。
 * 本用例锁死这几条不变量，特别是「锚点在上方/为负时不得再给出负坐标」——
 * 旧实现正是这里把浮窗顶出屏幕。
 */

#include <QtTest>
#include "pv/view/component/popup_position.h"

using pv::view::clamp_popup_position;

class TestPopupPosition : public QObject {
    Q_OBJECT
private slots:
    void anchorInsideHostUnchanged();
    void clampsRightOverflow();
    void clampsBottomOverflow();
    void clampsNegativeAnchorToMargin();
    void clampsTopOverflowToMargin();
    void hostSmallerThanPopupFallsBackToMargin();
    void zeroMargin();
};

void TestPopupPosition::anchorInsideHostUnchanged()
{
    const QPoint p = clamp_popup_position(QPoint(100, 120), QSize(420, 556),
                                          QSize(1280, 800), 8);
    QCOMPARE(p, QPoint(100, 120));
}

void TestPopupPosition::clampsRightOverflow()
{
    const QPoint p = clamp_popup_position(QPoint(1200, 100), QSize(420, 556),
                                          QSize(1280, 800), 8);
    QCOMPARE(p.x(), 1280 - 8 - 420);
    QCOMPARE(p.y(), 100);
}

void TestPopupPosition::clampsBottomOverflow()
{
    const QPoint p = clamp_popup_position(QPoint(100, 500), QSize(420, 556),
                                          QSize(1280, 800), 8);
    QCOMPARE(p.x(), 100);
    QCOMPARE(p.y(), 800 - 8 - 556);
}

void TestPopupPosition::clampsNegativeAnchorToMargin()
{
    // 旧实现（全局坐标 + availableGeometry 钳制）在跨 DPI 副屏上会给出
    // geom.bottom() - height - 8 这样的负 Y，浮窗只剩底部露在屏幕顶沿。
    const QPoint p = clamp_popup_position(QPoint(300, -480), QSize(420, 556),
                                          QSize(1280, 800), 8);
    QCOMPARE(p.x(), 300);
    QCOMPARE(p.y(), 8);
}

void TestPopupPosition::clampsTopOverflowToMargin()
{
    const QPoint p = clamp_popup_position(QPoint(300, -20), QSize(420, 556),
                                          QSize(1280, 800), 8);
    QCOMPARE(p.y(), 8);
}

void TestPopupPosition::hostSmallerThanPopupFallsBackToMargin()
{
    const QPoint p = clamp_popup_position(QPoint(-50, -50), QSize(420, 556),
                                          QSize(300, 200), 8);
    QCOMPARE(p, QPoint(8, 8));
}

void TestPopupPosition::zeroMargin()
{
    const QPoint p = clamp_popup_position(QPoint(-10, -10), QSize(420, 556),
                                          QSize(1280, 800), 0);
    QCOMPARE(p, QPoint(0, 0));
    const QPoint q = clamp_popup_position(QPoint(1000, 700), QSize(420, 556),
                                          QSize(1280, 800), 0);
    QCOMPARE(q, QPoint(1280 - 420, 800 - 556));
}

QTEST_MAIN(TestPopupPosition)
#include "test_popup_position.moc"
