// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "core/probe.h"  // For QTPILOT_EXPORT

#include <QPoint>
#include <QString>
#include <QWidget>

class QWindow;

namespace qtPilot {

/// @brief Mouse and keyboard input simulation using Qt event system.
///
/// Provides reliable input simulation for UI testing and automation.
/// Uses Qt's core event dispatching internally for clean runtime injection without QTest
/// dependencies.
///
/// All mouse positions are widget-local coordinates. If no position is
/// specified, the widget center is used.
///
/// Usage:
/// @code
///   // Click a button
///   InputSimulator::mouseClick(button);
///
///   // Type text into a line edit
///   InputSimulator::sendText(lineEdit, "Hello World");
///
///   // Send key combination
///   InputSimulator::sendKeySequence(widget, "Ctrl+S");
/// @endcode
class QTPILOT_EXPORT InputSimulator {
 public:
  /// Mouse button types
  enum class MouseButton { Left, Right, Middle };

  /// @brief Simulate mouse click (UI-01).
  /// @param widget Target widget
  /// @param button Mouse button to click
  /// @param pos Position relative to widget (default: center)
  /// @param modifiers Keyboard modifiers (Ctrl, Shift, Alt)
  static void mouseClick(QWidget* widget, MouseButton button = MouseButton::Left,
                         const QPoint& pos = QPoint(),
                         Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Simulate a mouse click at an explicit widget-local position.
  ///
  /// Unlike mouseClick(), QPoint(0, 0) is treated as the top-left corner, not
  /// as the sentinel for the widget centre.
  /// @param widget Target widget
  /// @param button Mouse button to click
  /// @param pos Explicit position relative to widget
  /// @param modifiers Keyboard modifiers (Ctrl, Shift, Alt)
  static void mouseClickAt(QWidget* widget, MouseButton button, const QPoint& pos,
                           Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Simulate mouse double-click.
  /// @param widget Target widget
  /// @param button Mouse button to double-click
  /// @param pos Position relative to widget (default: center)
  /// @param modifiers Keyboard modifiers
  static void mouseDoubleClick(QWidget* widget, MouseButton button = MouseButton::Left,
                               const QPoint& pos = QPoint(),
                               Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Simulate text input (UI-02).
  /// @param widget Target widget (should be focusable)
  /// @param text Text to type
  /// @param modifiers Keyboard modifiers held down for every character
  static void sendText(QWidget* widget, const QString& text,
                       Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Simulate key sequence (UI-02).
  /// @param widget Target widget
  /// @param sequence Key sequence string (e.g., "Ctrl+S", "Alt+F4")
  ///        Accepts standard QKeySequence format strings
  /// @note Only the first key combination is sent. A multi-chord sequence such
  ///       as "Ctrl+K, Ctrl+S" delivers Ctrl+K and reports success; see T11 in
  ///       docs/OBSERVABILITY-GAPS.md.
  static void sendKeySequence(QWidget* widget, const QString& sequence);

  /// @brief Simulate individual key press.
  /// @param widget Target widget
  /// @param key Qt key code
  /// @param modifiers Keyboard modifiers
  static void sendKey(QWidget* widget, Qt::Key key,
                      Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  // --- Extended mouse primitives for Computer Use Mode ---

  /// @brief Simulate mouse button press (without release).
  /// @param widget Target widget
  /// @param button Mouse button to press
  /// @param pos Position relative to widget (default: center)
  /// @param modifiers Keyboard modifiers
  static void mousePress(QWidget* widget, MouseButton button = MouseButton::Left,
                         const QPoint& pos = QPoint(),
                         Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Simulate mouse button release (without press).
  /// @param widget Target widget
  /// @param button Mouse button to release
  /// @param pos Position relative to widget (default: center)
  /// @param modifiers Keyboard modifiers
  static void mouseRelease(QWidget* widget, MouseButton button = MouseButton::Left,
                           const QPoint& pos = QPoint(),
                           Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Simulate mouse move to a position.
  /// @param widget Target widget
  /// @param pos Position relative to widget
  /// @param buttons Mouse buttons held during move (for drag)
  /// @param modifiers Keyboard modifiers
  static void mouseMove(QWidget* widget, const QPoint& pos, Qt::MouseButtons buttons = Qt::NoButton,
                        Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Simulate mouse wheel scroll.
  ///
  /// Constructs QWheelEvent manually (QTest has no wheel simulation).
  /// @param widget Target widget
  /// @param pos Position relative to widget (default: center)
  /// @param dx Horizontal scroll ticks (positive = right)
  /// @param dy Vertical scroll ticks (positive = up)
  /// @param modifiers Keyboard modifiers
  static void scroll(QWidget* widget, const QPoint& pos = QPoint(), int dx = 0, int dy = 0,
                     Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Simulate mouse drag from start to end position.
  ///
  /// Uses manual QMouseEvent construction (not QTest) for reliable
  /// press-move-release sequence. Positions are relative to the window.
  /// @param window Top-level window (used for childAt resolution)
  /// @param startPos Start position relative to window
  /// @param endPos End position relative to window
  /// @param button Mouse button to drag with
  /// @param modifiers Keyboard modifiers
  static void mouseDrag(QWidget* window, const QPoint& startPos, const QPoint& endPos,
                        MouseButton button = MouseButton::Left,
                        Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  // --- QWindow overloads (pure Qt Quick apps: QQuickWindow has no QWidget) ---
  //
  // Events are delivered with QCoreApplication::sendEvent(window, ...) using
  // window-local (scene) coordinates; a QQuickWindow routes them to the item
  // at that position via its own event delivery. Positions are window-local.

  /// @brief Click at a window-local position (press + release).
  static void mouseClick(QWindow* window, MouseButton button, const QPoint& pos,
                         Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Double-click at a window-local position.
  static void mouseDoubleClick(QWindow* window, MouseButton button, const QPoint& pos,
                               Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Press a mouse button at a window-local position (no release).
  static void mousePress(QWindow* window, MouseButton button, const QPoint& pos,
                         Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Release a mouse button at a window-local position (no press).
  static void mouseRelease(QWindow* window, MouseButton button, const QPoint& pos,
                           Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Move the mouse to a window-local position.
  static void mouseMove(QWindow* window, const QPoint& pos, Qt::MouseButtons buttons = Qt::NoButton,
                        Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Scroll at a window-local position.
  static void scroll(QWindow* window, const QPoint& pos, int dx, int dy,
                     Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Drag from start to end (window-local) with the button held.
  static void mouseDrag(QWindow* window, const QPoint& startPos, const QPoint& endPos,
                        MouseButton button = MouseButton::Left,
                        Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Type text into the window's focused item (per-character key events).
  /// @param window Target window
  /// @param text Text to type
  /// @param modifiers Keyboard modifiers held down for every character
  static void sendText(QWindow* window, const QString& text,
                       Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Send a single key (press + release) to the window's focused item.
  static void sendKey(QWindow* window, Qt::Key key,
                      Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief Send a key sequence (e.g. "Ctrl+S") to the window's focused item.
  /// @param window Target window
  /// @param sequence Key sequence string in QKeySequence::PortableText format
  static void sendKeySequence(QWindow* window, const QString& sequence);

  /// @brief Press and release @p key as the platform plugin delivers a keystroke.
  ///
  /// Goes through QtGui's window-system entry (qt_handleKeyEvent, as QTest's key presses on a
  /// QWindow do): the ShortcutOverride round, the shortcut map, then the window's focus object.
  /// The sendKey overloads skip the first two. Only the operating system's own translation of a
  /// physical key is left out, so no OS permission is needed (macOS asks for Accessibility to post
  /// key events from another process).
  static void sendKeyThroughWindowSystem(QWindow* window, Qt::Key key,
                                         Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// @brief sendKeyThroughWindowSystem for the first combination of @p sequence ("Ctrl+S").
  static void sendKeySequenceThroughWindowSystem(QWindow* window, const QString& sequence);

  /// @brief Type @p text through the window system, one key per character.
  static void sendTextThroughWindowSystem(QWindow* window, const QString& text,
                                          Qt::KeyboardModifiers modifiers = Qt::NoModifier);

  /// Convert MouseButton enum to Qt::MouseButton
  static Qt::MouseButton toQtButton(MouseButton button);
};

}  // namespace qtPilot
