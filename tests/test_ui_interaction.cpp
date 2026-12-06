// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#include "common/qt_matchers.h"
#include "core/object_registry.h"
#include "interaction/hit_test.h"
#include "interaction/input_simulator.h"
#include "interaction/screenshot.h"

#include <QApplication>
#include <QLineEdit>
#include <QMainWindow>
#include <QPointer>
#include <QPushButton>
#include <QSignalSpy>
#include <QSlider>
#include <QVBoxLayout>
#include <QWindow>
#include <QtTest>

using namespace qtPilot;
using namespace qtPilot::test;

class TestUIInteraction : public QObject {
  Q_OBJECT

 private slots:
  void initTestCase();
  void cleanupTestCase();

  // InputSimulator tests
  void testMouseClick();
  void testMouseClickPosition();
  void testSendText();
  void testSendKeySequence();
  void testMouseDragSliderOutsideBounds();
  void testMouseDragDeleteOnPress();
  void testSendTextWindowDeleteOnKey();
  void testSendKeyWindowDeleteOnKey();

  // The target dies in the first event processing InputSimulator does: the
  // call must return without touching it again.
  void testMouseClickTargetDeletedDuringPreparation();
  void testMouseDoubleClickTargetDeletedDuringPreparation();
  void testSendKeyTargetDeletedDuringPreparation();
  void testSendKeySequenceTargetDeletedDuringPreparation();
  void testSendTextTargetDeletedDuringPreparation();
  void testMouseDragTargetDeletedAfterPress();

  // Screenshot tests
  void testCaptureWidget();
  void testCaptureRegion();
  void testCaptureRegionEmptyAndOutOfBounds();

  // HitTest tests
  void testWidgetGeometry();
  void testWidgetGeometryExpectedMonadic();
  void testChildAt();

 private:
  QMainWindow* m_window = nullptr;
  QPushButton* m_button = nullptr;
  QLineEdit* m_lineEdit = nullptr;
};

void TestUIInteraction::initTestCase() {
  // Create test window with button and line edit
  m_window = new QMainWindow();
  m_window->setObjectName("testWindow");
  m_window->setGeometry(100, 100, 400, 300);

  QWidget* central = new QWidget(m_window);
  QVBoxLayout* layout = new QVBoxLayout(central);

  m_button = new QPushButton("Test Button", central);
  m_button->setObjectName("testButton");
  m_button->setMinimumSize(100, 30);
  layout->addWidget(m_button);

  m_lineEdit = new QLineEdit(central);
  m_lineEdit->setObjectName("testLineEdit");
  m_lineEdit->setMinimumSize(200, 30);
  layout->addWidget(m_lineEdit);

  m_window->setCentralWidget(central);
  m_window->show();

  // Process events to ensure widget is visible and rendered
  QApplication::processEvents();
}

void TestUIInteraction::cleanupTestCase() {
  delete m_window;
  m_window = nullptr;
  m_button = nullptr;
  m_lineEdit = nullptr;
}

// === InputSimulator tests ===

void TestUIInteraction::testMouseClick() {
  // Setup signal spy to detect click
  QSignalSpy spy(m_button, &QPushButton::clicked);
  QEXPECT_THAT(spy.isValid(), IsTrue());

  // Click the button using InputSimulator
  InputSimulator::mouseClick(m_button);

  // Verify click was detected
  QEXPECT_THAT(spy.count(), Eq(1));
}

void TestUIInteraction::testMouseClickPosition() {
  // Click at a specific position (10, 10) from top-left
  QSignalSpy spy(m_button, &QPushButton::clicked);
  QEXPECT_THAT(spy.isValid(), IsTrue());

  InputSimulator::mouseClick(m_button, InputSimulator::MouseButton::Left, QPoint(10, 10));

  // Verify click was detected
  QEXPECT_THAT(spy.count(), Eq(1));
}

void TestUIInteraction::testSendText() {
  // Clear the line edit first
  m_lineEdit->clear();
  QEXPECT_THAT(m_lineEdit->text(), QIsEmpty());

  // Type text into line edit
  InputSimulator::sendText(m_lineEdit, "Hello World");

  // Verify text was entered
  QEXPECT_THAT(m_lineEdit->text(), QStrEq("Hello World"));
}

void TestUIInteraction::testSendKeySequence() {
  // Setup: put some text in line edit
  m_lineEdit->setText("Select Me");
  m_lineEdit->setFocus();
  QApplication::processEvents();

  // Send Ctrl+A to select all
  InputSimulator::sendKeySequence(m_lineEdit, "Ctrl+A");
  QApplication::processEvents();

  // Verify all text is selected
  QEXPECT_THAT(m_lineEdit->selectedText(), QStrEq("Select Me"));
}

void TestUIInteraction::testMouseDragSliderOutsideBounds() {
  QWidget container;
  container.setGeometry(100, 100, 300, 120);
  auto* slider = new QSlider(Qt::Horizontal, &container);
  slider->setRange(0, 100);
  slider->setValue(0);
  slider->setGeometry(20, 40, 100, 30);
  container.show();
  QApplication::processEvents();

  // Drag from the left side of the slider to a point outside the slider's rect
  // (over the container). Move and Release must still route to the slider via
  // mouseGrabber()/startWidget rather than childAt(endPos).
  const QPoint startPos = slider->geometry().center() - QPoint(40, 0);
  const QPoint endPos(260, slider->geometry().center().y());
  InputSimulator::mouseDrag(&container, startPos, endPos);

  QEXPECT_THAT(slider->value(), Gt(0));
}

namespace {

class DeleteOnPressWidget : public QWidget {
 public:
  using QWidget::QWidget;

 protected:
  void mousePressEvent(QMouseEvent* event) override {
    event->accept();
    deleteLater();
  }
};

class DeleteOnKeyWindow : public QWindow {
 protected:
  void keyPressEvent(QKeyEvent* event) override {
    event->accept();
    delete this;
  }
};

}  // namespace

void TestUIInteraction::testMouseDragDeleteOnPress() {
  auto* host = new QWidget();
  host->setGeometry(100, 100, 200, 200);
  auto* child = new DeleteOnPressWidget(host);
  child->setGeometry(20, 20, 80, 80);
  host->show();
  QApplication::processEvents();

  QPointer<QWidget> hostGuard(host);
  QPointer<QWidget> childGuard(child);

  // Child deletes itself via deleteLater() on press; processEvents() runs inside
  // mouseDrag before Move/Release. Must not UAF.
  InputSimulator::mouseDrag(host, QPoint(50, 50), QPoint(150, 150));
  QApplication::processEvents();

  QEXPECT_THAT(childGuard.isNull(), IsTrue());
  QEXPECT_THAT(hostGuard.isNull(), IsFalse());
  delete host;
}

void TestUIInteraction::testSendTextWindowDeleteOnKey() {
  auto* win = new DeleteOnKeyWindow();
  win->setGeometry(100, 100, 100, 100);
  win->show();
  QApplication::processEvents();

  QPointer<QWindow> guard(win);
  InputSimulator::sendText(win, QStringLiteral("abc"));
  QEXPECT_THAT(guard.isNull(), IsTrue());
}

void TestUIInteraction::testSendKeyWindowDeleteOnKey() {
  auto* win = new DeleteOnKeyWindow();
  win->setGeometry(100, 100, 100, 100);
  win->show();
  QApplication::processEvents();

  QPointer<QWindow> guard(win);
  InputSimulator::sendKey(win, Qt::Key_A);
  QEXPECT_THAT(guard.isNull(), IsTrue());
}

namespace {

/// @brief A shown, parentless widget whose deletion is already queued, so it
/// dies inside the first processEvents() the code under test runs -- the way a
/// deleteLater()'d popup editor dies under a probe that is driving it.
template <typename W>
QPointer<W> widgetDyingOnNextEventLoop() {
  auto* widget = new W();
  widget->resize(120, 40);
  widget->show();
  QApplication::processEvents();
  const QPointer<W> guard(widget);
  QMetaObject::invokeMethod(qApp, [guard]() { delete guard.data(); }, Qt::QueuedConnection);
  return guard;
}

}  // namespace

void TestUIInteraction::testMouseClickTargetDeletedDuringPreparation() {
  const QPointer<QPushButton> button = widgetDyingOnNextEventLoop<QPushButton>();
  InputSimulator::mouseClick(button);
  QEXPECT_THAT(button.isNull(), IsTrue());
}

void TestUIInteraction::testMouseDoubleClickTargetDeletedDuringPreparation() {
  const QPointer<QPushButton> button = widgetDyingOnNextEventLoop<QPushButton>();
  InputSimulator::mouseDoubleClick(button);
  QEXPECT_THAT(button.isNull(), IsTrue());
}

void TestUIInteraction::testSendKeyTargetDeletedDuringPreparation() {
  const QPointer<QLineEdit> edit = widgetDyingOnNextEventLoop<QLineEdit>();
  InputSimulator::sendKey(edit, Qt::Key_A);
  QEXPECT_THAT(edit.isNull(), IsTrue());
}

void TestUIInteraction::testSendKeySequenceTargetDeletedDuringPreparation() {
  const QPointer<QLineEdit> edit = widgetDyingOnNextEventLoop<QLineEdit>();
  InputSimulator::sendKeySequence(edit, QStringLiteral("Ctrl+A"));
  QEXPECT_THAT(edit.isNull(), IsTrue());
}

void TestUIInteraction::testSendTextTargetDeletedDuringPreparation() {
  const QPointer<QLineEdit> edit = widgetDyingOnNextEventLoop<QLineEdit>();
  InputSimulator::sendText(edit, QStringLiteral("abc"));
  QEXPECT_THAT(edit.isNull(), IsTrue());
}

void TestUIInteraction::testMouseDragTargetDeletedAfterPress() {
  // mouseDrag pumps events only after the press, then resolves the end point
  // against the window.
  const QPointer<QWidget> window = widgetDyingOnNextEventLoop<QWidget>();
  InputSimulator::mouseDrag(window, QPoint(5, 5), QPoint(50, 20));
  QEXPECT_THAT(window.isNull(), IsTrue());
}

// === Screenshot tests ===

void TestUIInteraction::testCaptureWidget() {
  // Capture the button
  QByteArray base64 = Screenshot::captureWidget(m_button);

  // Verify we got some data
  QEXPECT_THAT(base64, QIsNotEmpty());

  // Decode and verify it's a PNG (starts with PNG signature)
  QByteArray decoded = QByteArray::fromBase64(base64);
  QEXPECT_THAT(decoded.size(), Gt(8));
  QEXPECT_THAT(decoded.startsWith("\x89PNG"), IsTrue());
}

void TestUIInteraction::testCaptureRegion() {
  // Capture a 50x50 region of the window
  QByteArray base64 = Screenshot::captureRegion(m_window, QRect(0, 0, 50, 50));

  // Verify we got some data
  QEXPECT_THAT(base64, QIsNotEmpty());

  // Decode and verify it's a PNG
  QByteArray decoded = QByteArray::fromBase64(base64);
  QEXPECT_THAT(decoded.size(), Gt(8));
  QEXPECT_THAT(decoded.startsWith("\x89PNG"), IsTrue());
}

void TestUIInteraction::testCaptureRegionEmptyAndOutOfBounds() {
  for (const QRect& region : {QRect(), QRect(0, 0, 0, 10), QRect(0, 0, -5, 10)}) {
    bool threwInvalidArgument = false;
    try {
      (void)Screenshot::captureRegion(m_window, region);
    } catch (const std::invalid_argument&) {
      threwInvalidArgument = true;
    }
    QVERIFY(threwInvalidArgument);
  }

  bool threwOutOfBounds = false;
  try {
    (void)Screenshot::captureRegion(m_window, QRect(10000, 10000, 50, 50));
  } catch (const std::exception&) {
    threwOutOfBounds = true;
  }
  QVERIFY(threwOutOfBounds);
}

// === HitTest tests ===

void TestUIInteraction::testWidgetGeometry() {
  // Get geometry of button
  QJsonObject geo = HitTest::widgetGeometry(m_button);

  // Verify all required fields are present
  QEXPECT_THAT(
      geo, AllOf(HasJsonField("local"), HasJsonField("global"), HasJsonField("devicePixelRatio")));

  // Verify local geometry
  QJsonObject local = geo["local"].toObject();
  QEXPECT_THAT(local, AllOf(HasJsonField("x"), HasJsonField("y"), HasJsonField("width", Gt(0)),
                            HasJsonField("height", Gt(0))));

  // Verify global geometry
  QJsonObject global = geo["global"].toObject();
  QEXPECT_THAT(global, AllOf(HasJsonField("x"), HasJsonField("y"), HasJsonField("width"),
                             HasJsonField("height")));

  // Verify devicePixelRatio is reasonable (usually 1.0, 1.5, 2.0)
  double dpr = geo["devicePixelRatio"].toDouble();
  QEXPECT_THAT(dpr, AllOf(Ge(1.0), Le(4.0)));
}

void TestUIInteraction::testWidgetGeometryExpectedMonadic() {
  auto res = HitTest::widgetGeometryExpected(m_button);
  QVERIFY(res.has_value());
  QEXPECT_THAT(res->contains(QStringLiteral("local")), IsTrue());
  QEXPECT_THAT(res->contains(QStringLiteral("global")), IsTrue());
  QEXPECT_THAT(res->contains(QStringLiteral("devicePixelRatio")), IsTrue());

  auto nullRes = HitTest::widgetGeometryExpected(nullptr);
  QVERIFY(!nullRes.has_value());
  QVERIFY(!nullRes.error().isEmpty());
}

void TestUIInteraction::testChildAt() {
  // Get the central widget
  QWidget* central = m_window->centralWidget();
  QEXPECT_THAT(central, NotNull());

  // Get layout to find button position
  QVBoxLayout* layout = qobject_cast<QVBoxLayout*>(central->layout());
  QEXPECT_THAT(layout, NotNull());

  // Map button center to central widget coordinates
  QPoint buttonCenter = m_button->rect().center();
  QPoint buttonCenterInCentral = m_button->mapTo(central, buttonCenter);

  // Find child at button position
  QWidget* found = HitTest::childAt(central, buttonCenterInCentral);

  // Should find the button (or at least not return nullptr)
  QEXPECT_THAT(found, NotNull());
  // The found widget should be the button or contain the button
  QEXPECT_THAT(found == m_button || found->findChild<QPushButton*>() == m_button, IsTrue());
}

QTEST_MAIN(TestUIInteraction)
#include "test_ui_interaction.moc"
