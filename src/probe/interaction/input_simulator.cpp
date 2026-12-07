// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#include "input_simulator.h"

#include "compat/compat_gui.h"

#include <algorithm>
#include <stdexcept>

#include <QAbstractEventDispatcher>
#include <QApplication>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMouseEvent>
#include <QPointer>
#include <QWheelEvent>
#include <QWindow>

#ifdef QTPILOT_HAS_GUI_PRIVATE
#include <qpa/qwindowsysteminterface.h>
#endif

QT_BEGIN_NAMESPACE
// QtGui's window-system key entry, exported for QTest, which declares it the same way
// (qtestkeyboard.h). A key press goes through the ShortcutOverride round and the shortcut map
// before reaching the window's focus object, as one from the platform plugin does. No default
// arguments here: QTest's declaration has them, and a second set in one translation unit is an
// error.
Q_GUI_EXPORT void qt_handleKeyEvent(QWindow* w, QEvent::Type t, int k, Qt::KeyboardModifiers mods,
                                    const QString& text, bool autorep, ushort count);
QT_END_NAMESPACE

namespace qtPilot {

void InputSimulator::mouseClick(QWidget* widget, MouseButton button, const QPoint& pos,
                                Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("mouseClick: widget cannot be null");
  }

  mouseClickAt(widget, button, pos.isNull() ? widget->rect().center() : pos, modifiers);
}

void InputSimulator::mouseClickAt(QWidget* widget, MouseButton button, const QPoint& pos,
                                  Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("mouseClickAt: widget cannot be null");
  }

  // Every processEvents() below can run application code that deletes the
  // widget (a deleteLater()'d popup), so the guard is taken before the first.
  const QPointer<QWidget> guard(widget);

  // Ensure widget is visible and ready for input
  widget->activateWindow();
  widget->raise();
  QApplication::processEvents();
  if (!guard) {
    return;
  }
  widget->setFocus();
  QApplication::processEvents();
  if (!guard) {
    return;
  }

  // QTest::mouseClick() also treats QPoint(0, 0) as its centre sentinel, so
  // deliver the pair directly to preserve an explicit top-left position.
  const Qt::MouseButton qtButton = toQtButton(button);
  const QPoint globalPos = widget->mapToGlobal(pos);
  QMouseEvent press(QEvent::MouseButtonPress, QPointF(pos), QPointF(globalPos), qtButton, qtButton,
                    modifiers);
  QCoreApplication::sendEvent(widget, &press);
  QCoreApplication::processEvents();
  if (!guard) {
    return;
  }

  QMouseEvent release(QEvent::MouseButtonRelease, QPointF(pos), QPointF(globalPos), qtButton,
                      Qt::NoButton, modifiers);
  QCoreApplication::sendEvent(widget, &release);
  QCoreApplication::processEvents();
}

void InputSimulator::mouseDoubleClick(QWidget* widget, MouseButton button, const QPoint& pos,
                                      Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("mouseDoubleClick: widget cannot be null");
  }

  // Use widget center if no position specified
  QPoint clickPos = pos.isNull() ? widget->rect().center() : pos;

  const QPointer<QWidget> guard(widget);

  // Ensure widget is visible and ready for input
  widget->activateWindow();
  widget->raise();
  QApplication::processEvents();
  if (!guard) {
    return;
  }

  const Qt::MouseButton qtButton = toQtButton(button);
  const QPoint globalPos = widget->mapToGlobal(clickPos);

  QMouseEvent press(QEvent::MouseButtonPress, QPointF(clickPos), QPointF(globalPos), qtButton,
                    qtButton, modifiers);
  QCoreApplication::sendEvent(widget, &press);
  QCoreApplication::processEvents();
  if (!guard) {
    return;
  }

  QMouseEvent release(QEvent::MouseButtonRelease, QPointF(clickPos), QPointF(globalPos), qtButton,
                      Qt::NoButton, modifiers);
  QCoreApplication::sendEvent(widget, &release);
  QCoreApplication::processEvents();
  if (!guard) {
    return;
  }

  QMouseEvent dblClick(QEvent::MouseButtonDblClick, QPointF(clickPos), QPointF(globalPos), qtButton,
                       qtButton, modifiers);
  QCoreApplication::sendEvent(widget, &dblClick);
  QCoreApplication::processEvents();
  if (!guard) {
    return;
  }

  QMouseEvent release2(QEvent::MouseButtonRelease, QPointF(clickPos), QPointF(globalPos), qtButton,
                       Qt::NoButton, modifiers);
  QCoreApplication::sendEvent(widget, &release2);
  QCoreApplication::processEvents();
}

void InputSimulator::sendText(QWidget* widget, const QString& text,
                              Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("sendText: widget cannot be null");
  }

  const QPointer<QWidget> guard(widget);

  // Ensure widget has focus for keyboard input
  widget->setFocus();
  QApplication::processEvents();

  for (const QChar ch : text) {
    if (!guard) {
      break;
    }
    QString s(ch);
    int key;
    switch (ch.unicode()) {
      case u'\n':
      case u'\r':
        key = Qt::Key_Return;
        break;
      case u'\t':
        key = Qt::Key_Tab;
        break;
      case u'\b':
        key = Qt::Key_Backspace;
        break;
      default:
        key = ch.toUpper().unicode();
        break;
    }
    QKeyEvent press(QEvent::KeyPress, key, modifiers, s);
    QCoreApplication::sendEvent(widget, &press);
    if (!guard) {
      break;
    }
    QKeyEvent release(QEvent::KeyRelease, key, modifiers, s);
    QCoreApplication::sendEvent(widget, &release);
  }
  QCoreApplication::processEvents();
}

void InputSimulator::sendKeySequence(QWidget* widget, const QString& sequence) {
  if (!widget) {
    throw std::invalid_argument("sendKeySequence: widget cannot be null");
  }

  // Parse sequence string like "Ctrl+Shift+A" or "Ctrl+S"
  QKeySequence keySeq(sequence, QKeySequence::PortableText);

  if (keySeq.isEmpty()) {
    throw std::invalid_argument("sendKeySequence: invalid key sequence '" + sequence.toStdString() +
                                "'");
  }

  const QPointer<QWidget> guard(widget);
  widget->setFocus();
  QApplication::processEvents();
  if (!guard) {
    return;
  }

  // Only the first key combination is sent: a multi-chord sequence such as
  // "Ctrl+K, Ctrl+S" delivers Ctrl+K and reports success. Tracked as T11 in
  // docs/OBSERVABILITY-GAPS.md -- no app we drive uses chorded
  // shortcuts yet, and closing it means deciding inter-chord timing and what a
  // partial failure reports.
  Qt::Key extractedKey;
  Qt::KeyboardModifiers mods;
  qtPilot::compat::extractKeyCombination(keySeq, 0, extractedKey, mods);

  sendKey(widget, extractedKey, mods);
}

void InputSimulator::sendKey(QWidget* widget, Qt::Key key, Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("sendKey: widget cannot be null");
  }

  const QPointer<QWidget> guard(widget);
  widget->setFocus();
  QApplication::processEvents();
  if (!guard) {
    return;
  }

  QKeyEvent press(QEvent::KeyPress, key, modifiers);
  QCoreApplication::sendEvent(widget, &press);
  if (!guard) {
    return;
  }
  QKeyEvent release(QEvent::KeyRelease, key, modifiers);
  QCoreApplication::sendEvent(widget, &release);
  QCoreApplication::processEvents();
}

Qt::MouseButton InputSimulator::toQtButton(MouseButton button) {
  switch (button) {
    case MouseButton::Left:
      return Qt::LeftButton;
    case MouseButton::Right:
      return Qt::RightButton;
    case MouseButton::Middle:
      return Qt::MiddleButton;
    default:
      return Qt::LeftButton;
  }
}

// --- Extended mouse primitives for Computer Use Mode ---

void InputSimulator::mousePress(QWidget* widget, MouseButton button, const QPoint& pos,
                                Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("mousePress: widget cannot be null");
  }

  QPoint localPos = pos.isNull() ? widget->rect().center() : pos;
  QPoint globalPos = widget->mapToGlobal(localPos);
  Qt::MouseButton qtButton = toQtButton(button);

  QMouseEvent event(QEvent::MouseButtonPress, QPointF(localPos), QPointF(globalPos), qtButton,
                    qtButton, modifiers);
  QCoreApplication::sendEvent(widget, &event);
  QApplication::processEvents();
}

void InputSimulator::mouseRelease(QWidget* widget, MouseButton button, const QPoint& pos,
                                  Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("mouseRelease: widget cannot be null");
  }

  QPoint localPos = pos.isNull() ? widget->rect().center() : pos;
  QPoint globalPos = widget->mapToGlobal(localPos);
  Qt::MouseButton qtButton = toQtButton(button);

  // After release, no buttons are held
  QMouseEvent event(QEvent::MouseButtonRelease, QPointF(localPos), QPointF(globalPos), qtButton,
                    Qt::NoButton, modifiers);
  QCoreApplication::sendEvent(widget, &event);
  QApplication::processEvents();
}

void InputSimulator::mouseMove(QWidget* widget, const QPoint& pos, Qt::MouseButtons buttons,
                               Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("mouseMove: widget cannot be null");
  }

  QPoint globalPos = widget->mapToGlobal(pos);

  QMouseEvent event(QEvent::MouseMove, QPointF(pos), QPointF(globalPos), Qt::NoButton, buttons,
                    modifiers);
  QCoreApplication::sendEvent(widget, &event);
  QApplication::processEvents();
}

void InputSimulator::scroll(QWidget* widget, const QPoint& pos, int dx, int dy,
                            Qt::KeyboardModifiers modifiers) {
  if (!widget) {
    throw std::invalid_argument("scroll: widget cannot be null");
  }

  QPoint localPos = pos.isNull() ? widget->rect().center() : pos;
  QPoint globalPos = widget->mapToGlobal(localPos);

  // 120 units = 1 standard mouse wheel tick (15 degrees)
  QPoint angleDelta(dx * 120, dy * 120);
  QPoint pixelDelta(0, 0);

  QWheelEvent event(QPointF(localPos), QPointF(globalPos), pixelDelta, angleDelta, Qt::NoButton,
                    modifiers, Qt::NoScrollPhase,
                    false  // not inverted
  );
  QCoreApplication::sendEvent(widget, &event);
  QApplication::processEvents();
}

void InputSimulator::mouseDrag(QWidget* window, const QPoint& startPos, const QPoint& endPos,
                               MouseButton button, Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("mouseDrag: window cannot be null");
  }

  Qt::MouseButton qtButton = toQtButton(button);

  // Resolve start widget and local coordinates
  QWidget* startWidget = window->childAt(startPos);
  if (!startWidget)
    startWidget = window;
  QPoint localStart = startWidget->mapFrom(window, startPos);
  QPoint globalStart = startWidget->mapToGlobal(localStart);

  QPointer<QWidget> windowGuard(window);
  QPointer<QWidget> startGuard(startWidget);

  // Press at start position
  QMouseEvent pressEvent(QEvent::MouseButtonPress, QPointF(localStart), QPointF(globalStart),
                         qtButton, qtButton, modifiers);
  QCoreApplication::sendEvent(startWidget, &pressEvent);
  QApplication::processEvents();
  if (!windowGuard) {
    return;
  }

  // Route Move/Release to the active mouse grabber or startWidget rather than
  // childAt(endPos), so drags that leave the widget's bounds still complete.
  QWidget* moveTarget = QWidget::mouseGrabber();
  if (!moveTarget) {
    moveTarget = startGuard.data();
  }
  if (!moveTarget) {
    return;
  }
  QPointer<QWidget> moveGuard(moveTarget);
  QPoint localEnd = moveTarget->mapFrom(window, endPos);
  QPoint globalEnd = moveTarget->mapToGlobal(localEnd);

  // Move to end position (button held)
  QMouseEvent moveEvent(QEvent::MouseMove, QPointF(localEnd), QPointF(globalEnd), Qt::NoButton,
                        qtButton, modifiers);
  QCoreApplication::sendEvent(moveTarget, &moveEvent);
  QApplication::processEvents();
  if (!windowGuard) {
    return;
  }

  QWidget* releaseTarget = QWidget::mouseGrabber();
  if (!releaseTarget) {
    releaseTarget = moveGuard ? moveGuard.data() : startGuard.data();
  }
  if (!releaseTarget) {
    return;
  }
  QPoint localRelease = releaseTarget->mapFrom(window, endPos);
  QPoint globalRelease = releaseTarget->mapToGlobal(localRelease);

  // Release at end position
  QMouseEvent releaseEvent(QEvent::MouseButtonRelease, QPointF(localRelease),
                           QPointF(globalRelease), qtButton, Qt::NoButton, modifiers);
  QCoreApplication::sendEvent(releaseTarget, &releaseEvent);
  QApplication::processEvents();
}

// --- QWindow overloads (pure Qt Quick apps) ---

namespace {

// The window overloads always receive an explicit, bounds-resolved position
// from the Computer-Use dispatch layer, so there is no "default to center"
// convenience here — that would misread a legitimate (0,0) top-left position
// (QPoint(0,0).isNull() is true) as "unset".

// Input frames delivered within the same millisecond must still advance. Besides timing,
// Qt uses setTimestamp() on a press to initialize the persistent pointer's press origin.
ulong nextWindowMouseTimestamp() {
  static QElapsedTimer s_clock;
  static ulong s_previous = 0;
  if (!s_clock.isValid())
    s_clock.start();
  const auto elapsed = static_cast<ulong>(s_clock.elapsed());
  s_previous = (std::max)(s_previous + 1, elapsed + 1);
  return s_previous;
}

/// @brief Deliver a QMouseEvent to a window at a local position.
void sendMouseToWindow(QWindow* window, QEvent::Type type, const QPoint& localPos,
                       Qt::MouseButton button, Qt::MouseButtons buttons,
                       Qt::KeyboardModifiers modifiers) {
  QPoint globalPos = window->mapToGlobal(localPos);
  QMouseEvent event(type, QPointF(localPos), QPointF(globalPos), button, buttons, modifiers);
  event.setTimestamp(nextWindowMouseTimestamp());
  QCoreApplication::sendEvent(window, &event);
  QCoreApplication::processEvents();
}

}  // namespace

void InputSimulator::mousePress(QWindow* window, MouseButton button, const QPoint& pos,
                                Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("mousePress: window cannot be null");
  }
  QPointer<QWindow> guard(window);
  Qt::MouseButton qtButton = toQtButton(button);
  sendMouseToWindow(window, QEvent::MouseButtonPress, pos, qtButton, qtButton, modifiers);
}

void InputSimulator::mouseRelease(QWindow* window, MouseButton button, const QPoint& pos,
                                  Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("mouseRelease: window cannot be null");
  }
  QPointer<QWindow> guard(window);
  sendMouseToWindow(window, QEvent::MouseButtonRelease, pos, toQtButton(button), Qt::NoButton,
                    modifiers);
}

void InputSimulator::mouseClick(QWindow* window, MouseButton button, const QPoint& pos,
                                Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("mouseClick: window cannot be null");
  }
  // Each primitive pumps the event loop; if a handler destroys the window
  // (e.g. clicking a "Close" control), bail before re-dereferencing it.
  QPointer<QWindow> guard(window);
  mousePress(window, button, pos, modifiers);
  if (!guard)
    return;
  mouseRelease(window, button, pos, modifiers);
}

void InputSimulator::mouseDoubleClick(QWindow* window, MouseButton button, const QPoint& pos,
                                      Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("mouseDoubleClick: window cannot be null");
  }
  QPointer<QWindow> guard(window);
  Qt::MouseButton qtButton = toQtButton(button);
  // Qt delivers a double-click as press, release, dblclick, release — the second
  // physical press arrives AS the MouseButtonDblClick, not a separate press, so
  // there is no extra MousePress (which would fire a spurious onPressed).
  mousePress(window, button, pos, modifiers);
  if (!guard)
    return;
  mouseRelease(window, button, pos, modifiers);
  if (!guard)
    return;
  sendMouseToWindow(window, QEvent::MouseButtonDblClick, pos, qtButton, qtButton, modifiers);
  if (!guard)
    return;
  mouseRelease(window, button, pos, modifiers);
}

void InputSimulator::mouseMove(QWindow* window, const QPoint& pos, Qt::MouseButtons buttons,
                               Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("mouseMove: window cannot be null");
  }
  QPointer<QWindow> guard(window);
  sendMouseToWindow(window, QEvent::MouseMove, pos, Qt::NoButton, buttons, modifiers);
}

void InputSimulator::scroll(QWindow* window, const QPoint& pos, int dx, int dy,
                            Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("scroll: window cannot be null");
  }
  QPointer<QWindow> guard(window);
  QPoint localPos = pos;
  QPoint globalPos = window->mapToGlobal(localPos);

  // 120 units = 1 standard mouse wheel tick (15 degrees)
  QPoint angleDelta(dx * 120, dy * 120);
  QPoint pixelDelta(0, 0);

  QWheelEvent event(QPointF(localPos), QPointF(globalPos), pixelDelta, angleDelta, Qt::NoButton,
                    modifiers, Qt::NoScrollPhase, false);
  QCoreApplication::sendEvent(window, &event);
  if (guard) {
    QCoreApplication::processEvents();
  }
}

void InputSimulator::mouseDrag(QWindow* window, const QPoint& startPos, const QPoint& endPos,
                               MouseButton button, Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("mouseDrag: window cannot be null");
  }
  Qt::MouseButton qtButton = toQtButton(button);
  // QQuickWindow routes each event to the item at the scene position; no
  // childAt resolution is needed (unlike the QWidget path). Guard against the
  // window being destroyed by a handler between pumped events.
  QPointer<QWindow> guard(window);
  sendMouseToWindow(window, QEvent::MouseButtonPress, startPos, qtButton, qtButton, modifiers);
  if (!guard)
    return;
  sendMouseToWindow(window, QEvent::MouseMove, endPos, Qt::NoButton, qtButton, modifiers);
  if (!guard)
    return;
  sendMouseToWindow(window, QEvent::MouseButtonRelease, endPos, qtButton, Qt::NoButton, modifiers);
}

void InputSimulator::sendText(QWindow* window, const QString& text,
                              Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("sendText: window cannot be null");
  }
  // Deliver each character as a key press+release carrying its text; a
  // QQuickWindow forwards these to its focused item (e.g. a TextInput).
  // Guard against window destruction mid-loop by a key handler.
  QPointer<QWindow> guard(window);
  for (const QChar ch : text) {
    if (!guard)
      break;
    QString s(ch);
    int key;
    switch (ch.unicode()) {
      case u'\n':
      case u'\r':
        key = Qt::Key_Return;  // so QML onAccepted / Keys.onReturnPressed fires
        break;
      case u'\t':
        key = Qt::Key_Tab;
        break;
      case u'\b':
        key = Qt::Key_Backspace;
        break;
      default:
        // ASCII letters/digits/punctuation map 1:1 to Qt::Key_* by their
        // uppercased code point (Qt keys are case-insensitive — the letter case
        // lives in text()). Non-ASCII gets a best-effort code; text() carries
        // the actual character for insertion regardless.
        key = ch.toUpper().unicode();
        break;
    }
    QKeyEvent press(QEvent::KeyPress, key, modifiers, s);
    QCoreApplication::sendEvent(window, &press);
    if (!guard)
      break;
    QKeyEvent release(QEvent::KeyRelease, key, modifiers, s);
    QCoreApplication::sendEvent(window, &release);
  }
  if (guard) {
    QCoreApplication::processEvents();
  }
}

void InputSimulator::sendKey(QWindow* window, Qt::Key key, Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("sendKey: window cannot be null");
  }
  QPointer<QWindow> guard(window);
  QKeyEvent press(QEvent::KeyPress, key, modifiers);
  QCoreApplication::sendEvent(window, &press);
  if (!guard) {
    return;
  }
  QKeyEvent release(QEvent::KeyRelease, key, modifiers);
  QCoreApplication::sendEvent(window, &release);
  if (guard) {
    QCoreApplication::processEvents();
  }
}

void InputSimulator::sendKeySequence(QWindow* window, const QString& sequence) {
  if (!window) {
    throw std::invalid_argument("sendKeySequence: window cannot be null");
  }

  QKeySequence keySeq(sequence, QKeySequence::PortableText);
  if (keySeq.isEmpty()) {
    throw std::invalid_argument("sendKeySequence: invalid key sequence '" + sequence.toStdString() +
                                "'");
  }

  // Mirrors the QWidget overload: only the first key combination is sent, so a
  // multi-chord sequence is silently half-delivered (T11 in
  // docs/OBSERVABILITY-GAPS.md).
  Qt::Key extractedKey;
  Qt::KeyboardModifiers mods;
  qtPilot::compat::extractKeyCombination(keySeq, 0, extractedKey, mods);

  // No setFocus() equivalent here -- a QWindow delivers to whatever item
  // currently holds focus, which is what the caller wants for a shortcut.
  sendKey(window, extractedKey, mods);
}

namespace {

/// Run the event loop once, so a key's effects land before the call answers. A key can end an
/// event loop (Escape on a modal dialog), which interrupts the dispatcher. On macOS the wake-up
/// posted for the loop being ended is spent by this nested round, and an app that receives no other
/// event (one that isn't in front) then sleeps in that loop with its posted events held back.
/// Interrupting again posts another wake-up; a loop that was not ending just goes round once more.
void letEffectsLand() {
  QCoreApplication::processEvents();
#ifdef Q_OS_MACOS
  if (QAbstractEventDispatcher* dispatcher = QAbstractEventDispatcher::instance()) {
    dispatcher->interrupt();
  }
#endif
}

/// Make @p window the application's focus window, where a keyboard's key arrives. Qt answers a
/// key only there: the shortcut map and a Quick window's focus item ignore any other window. The
/// change is reported as the platform plugin reports one, because asking the platform to activate
/// the window is refused when the system won't bring the app to the front (a CI Mac's session).
void giveKeyboardTo(QWindow* window) {
  if (QGuiApplication::focusWindow() == window) {
    return;
  }
#ifdef QTPILOT_HAS_GUI_PRIVATE
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
  QWindowSystemInterface::handleFocusWindowChanged(window, Qt::OtherFocusReason);
#else
  QWindowSystemInterface::handleWindowActivated(window, Qt::OtherFocusReason);
#endif
  // In order, after the reports already queued: not every event dispatcher hands these on.
  QWindowSystemInterface::sendWindowSystemEvents(QEventLoop::AllEvents);
#else
  window->requestActivate();
#endif
  letEffectsLand();
}

/// One key event into @p window, as the platform plugin delivers one: not a repeat, counted once.
void deliverKey(QWindow* window, QEvent::Type type, Qt::Key key, Qt::KeyboardModifiers modifiers,
                const QString& text) {
  qt_handleKeyEvent(window, type, key, modifiers, text, false, 1);
}

/// The text a keyboard sends with @p key, as QTest::keyToAscii gives it: what a text field
/// would insert. Keys that insert nothing, and chords with Ctrl or Meta, send none.
QString keyText(Qt::Key key, Qt::KeyboardModifiers modifiers) {
  if (modifiers & (Qt::ControlModifier | Qt::MetaModifier)) {
    return {};
  }
  switch (key) {
    case Qt::Key_Return:
    case Qt::Key_Enter:
      return QStringLiteral("\r");
    case Qt::Key_Tab:
      return QStringLiteral("\t");
    case Qt::Key_Backspace:
      return QStringLiteral("\b");
    case Qt::Key_Escape:
      return QStringLiteral("\x1b");
    case Qt::Key_Delete:
      return QStringLiteral("\x7f");
    case Qt::Key_Space:
      return QStringLiteral(" ");
    default:
      break;
  }
  if (key >= Qt::Key_A && key <= Qt::Key_Z) {
    const QChar letter(static_cast<char16_t>(key));
    return (modifiers & Qt::ShiftModifier) ? QString(letter) : QString(letter.toLower());
  }
  if (key >= Qt::Key_Space && key <= Qt::Key_AsciiTilde) {
    return QString(QChar(static_cast<char16_t>(key)));
  }
  return {};
}

}  // namespace

void InputSimulator::sendKeyThroughWindowSystem(QWindow* window, Qt::Key key,
                                                Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("sendKeyThroughWindowSystem: window cannot be null");
  }
  const QString text = keyText(key, modifiers);
  QPointer<QWindow> guard(window);
  giveKeyboardTo(window);
  deliverKey(window, QEvent::KeyPress, key, modifiers, text);
  letEffectsLand();
  if (!guard) {
    return;  // the key closed its window, as Escape on a dialog does
  }
  deliverKey(window, QEvent::KeyRelease, key, modifiers, text);
  letEffectsLand();
}

void InputSimulator::sendKeySequenceThroughWindowSystem(QWindow* window, const QString& sequence) {
  if (!window) {
    throw std::invalid_argument("sendKeySequenceThroughWindowSystem: window cannot be null");
  }
  QKeySequence keySeq(sequence, QKeySequence::PortableText);
  if (keySeq.isEmpty()) {
    throw std::invalid_argument("sendKeySequenceThroughWindowSystem: invalid key sequence '" +
                                sequence.toStdString() + "'");
  }
  Qt::Key key;
  Qt::KeyboardModifiers modifiers;
  qtPilot::compat::extractKeyCombination(keySeq, 0, key, modifiers);
  sendKeyThroughWindowSystem(window, key, modifiers);
}

void InputSimulator::sendTextThroughWindowSystem(QWindow* window, const QString& text,
                                                 Qt::KeyboardModifiers modifiers) {
  if (!window) {
    throw std::invalid_argument("sendTextThroughWindowSystem: window cannot be null");
  }
  QPointer<QWindow> guard(window);
  giveKeyboardTo(window);
  for (const QChar ch : text) {
    if (!guard) {
      return;
    }
    const QString one(ch);
    const auto key = static_cast<Qt::Key>(ch.isLetter() ? ch.toUpper().unicode() : ch.unicode());
    deliverKey(window, QEvent::KeyPress, key, modifiers, one);
    if (guard) {
      deliverKey(window, QEvent::KeyRelease, key, modifiers, one);
    }
  }
  if (guard) {
    letEffectsLand();
  }
}

}  // namespace qtPilot
