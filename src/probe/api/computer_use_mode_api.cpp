// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#include "api/computer_use_mode_api.h"

#include "api/error_codes.h"
#include "api/response_envelope.h"
#include "interaction/hit_test.h"
#include "interaction/input_simulator.h"
#include "interaction/key_name_mapper.h"
#include "interaction/modifier_parser.h"
#include "interaction/screenshot.h"

#include <QAbstractScrollArea>
#include <QApplication>
#include <QCursor>
#include <QDateTime>
#include <QGraphicsProxyWidget>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QThread>
#include <QWidget>
#include <QWindow>

namespace qtPilot {

// ============================================================================
// Internal helpers (file-scope, not in header)
// ============================================================================

namespace {

/// @brief Parse JSON params string into QJsonObject.
QJsonObject parseParams(const QString& params) {
  if (params.isEmpty()) {
    return QJsonObject();
  }
  const QJsonDocument doc = QJsonDocument::fromJson(params.toUtf8());
  return doc.isObject() ? doc.object() : QJsonObject();
}

/// @brief Serialize a response envelope to compact JSON string.
QString envelopeToString(const QJsonObject& envelope) {
  return QString::fromUtf8(QJsonDocument(envelope).toJson(QJsonDocument::Compact));
}

/// @brief A resolved computer-use target: either a QWidget (Widgets app) or a
///        top-level QWindow / QQuickWindow (pure Qt Quick app).
struct CuTarget {
  // Both QPointers: an action routinely destroys its own target -- a click on
  // OK, or Escape, closes a delete-on-close dialog inside the event processing
  // the action runs -- and the handler then has to see null, not freed memory.
  QPointer<QWidget> widget;
  QPointer<QWindow> window;
  bool isWindow() const { return !window.isNull(); }
};

/// @brief Resolve the active target: a top-level QWidget or QWindow/QQuickWindow.
///
/// A focused real window (e.g. a QQuickWindow) is preferred first — this handles
/// hybrid apps where a QApplication hosts a focused QQuickWindow — but the
/// internal QWidgetWindow backing store of a Widgets app is skipped so those
/// apps still resolve to their QWidget (which has childAt hit resolution). The
/// QApplication cast guards the Widgets-only statics under a pure QGuiApplication.
/// @throws JsonRpcException if no active window found.
CuTarget getActiveTarget() {
  auto* coreApp = QCoreApplication::instance();
  auto* guiApp = qobject_cast<QGuiApplication*>(coreApp);

  if (guiApp) {
    if (QWindow* focus = guiApp->focusWindow()) {
      if (focus->isVisible() && !focus->inherits("QWidgetWindow"))
        return {nullptr, focus};
    }
  }

  if (qobject_cast<QApplication*>(coreApp)) {
    if (QWidget* window = QApplication::activeWindow())
      return {window, nullptr};
    // No active window: the app is in the background, which on macOS it stays unless the user
    // brings it forward. Fall back to a real on-screen window, preferring a main window. A widget
    // embedded in a QGraphicsScene is also "top-level" and visible, but it is drawn into the
    // scene and never shown on screen, so events resolved against it never reach the window the
    // caller is looking at.
    QWidget* fallback = nullptr;
    const auto topLevels = QApplication::topLevelWidgets();
    for (QWidget* w : topLevels) {
      if (!w->isVisible() || w->graphicsProxyWidget())
        continue;
      if (w->inherits("QMainWindow"))
        return {w, nullptr};
      if (!fallback)
        fallback = w;
    }
    if (fallback)
      return {fallback, nullptr};
  }

  if (guiApp) {
    const auto windows = guiApp->topLevelWindows();
    for (QWindow* w : windows) {
      if (w->isVisible() && !w->inherits("QWidgetWindow"))
        return {nullptr, w};
    }
  }

  throw JsonRpcException(
      ErrorCode::kNoActiveWindow, QStringLiteral("No active Qt window found"),
      QJsonObject{
          {QStringLiteral("hint"), QStringLiteral("Ensure the application has a visible window")}});
}

/// @brief Result of resolving a coordinate to a target widget.
struct ResolvedTarget {
  QWidget* widget;
  QPoint localPos;
};

/// @brief Resolve a coordinate to a target widget and local position.
/// @param window The active window for window-relative coordinates.
/// @param x X coordinate
/// @param y Y coordinate
/// @param screenAbsolute If true, treat x,y as screen-absolute coordinates.
/// @throws JsonRpcException if coordinates are out of bounds.
ResolvedTarget resolveWindowCoordinate(QWidget* window, int x, int y, bool screenAbsolute) {
  if (screenAbsolute) {
    QPoint globalPos(x, y);
    QWidget* target = QApplication::widgetAt(globalPos);
    // If no widget was found at unscaled coordinates on a High-DPI display,
    // retry scaling physical screen coordinates to logical screen coordinates.
    const qreal dpr = window ? window->devicePixelRatio() : 1.0;
    if (!target && dpr > 1.0) {
      globalPos = QPoint(qRound(x / dpr), qRound(y / dpr));
      target = QApplication::widgetAt(globalPos);
    }
    if (!target) {
      if (window) {
        const QPoint windowLocal = window->mapFromGlobal(globalPos);
        const QSize winSize = window->size();
        if (windowLocal.x() >= 0 && windowLocal.y() >= 0 && windowLocal.x() < winSize.width() &&
            windowLocal.y() < winSize.height()) {
          if (QWidget* child = window->childAt(windowLocal)) {
            return {child, child->mapFrom(window, windowLocal)};
          }
          return {window, windowLocal};
        }
      }
      throw JsonRpcException(
          ErrorCode::kCoordinateOutOfBounds,
          QStringLiteral("No widget found at screen coordinates (%1, %2)").arg(x).arg(y),
          QJsonObject{{QStringLiteral("x"), x},
                      {QStringLiteral("y"), y},
                      {QStringLiteral("screenAbsolute"), true}});
    }
    QPoint localPos = target->mapFromGlobal(globalPos);
    return {target, localPos};
  }

  // Window-relative: bounds-check against window size
  QSize winSize = window->size();
  if (x < 0 || y < 0 || x >= winSize.width() || y >= winSize.height()) {
    throw JsonRpcException(
        ErrorCode::kCoordinateOutOfBounds,
        QStringLiteral("Coordinates (%1, %2) out of bounds for window size (%3 x %4)")
            .arg(x)
            .arg(y)
            .arg(winSize.width())
            .arg(winSize.height()),
        QJsonObject{{QStringLiteral("x"), x},
                    {QStringLiteral("y"), y},
                    {QStringLiteral("windowWidth"), winSize.width()},
                    {QStringLiteral("windowHeight"), winSize.height()}});
  }

  // Find deepest child widget at this position
  QWidget* child = window->childAt(QPoint(x, y));
  if (child) {
    QPoint localPos = child->mapFrom(window, QPoint(x, y));
    return {child, localPos};
  }

  // No child found - target is the window itself
  return {window, QPoint(x, y)};
}

/// @brief Resolve a coordinate to a window-local point for a QWindow target.
/// @throws JsonRpcException if window-relative coordinates are out of bounds.
QPoint resolveWindowLocal(QWindow* window, int x, int y, bool screenAbsolute) {
  // Bounds-check the window-local point on BOTH paths.
  QPoint local = screenAbsolute ? window->mapFromGlobal(QPoint(x, y)) : QPoint(x, y);
  const qreal dpr = window->devicePixelRatio();
  const QSize winSize = window->size();

  // If screen-absolute coordinates fall outside bounds on a High-DPI display,
  // retry by scaling physical screen coordinates to logical screen coordinates.
  if (screenAbsolute && dpr > 1.0 &&
      (local.x() < 0 || local.y() < 0 || local.x() >= winSize.width() ||
       local.y() >= winSize.height())) {
    local = window->mapFromGlobal(QPoint(qRound(x / dpr), qRound(y / dpr)));
  }

  if (local.x() < 0 || local.y() < 0 || local.x() >= winSize.width() ||
      local.y() >= winSize.height()) {
    throw JsonRpcException(
        ErrorCode::kCoordinateOutOfBounds,
        QStringLiteral("Coordinates (%1, %2) out of bounds for window size (%3 x %4)")
            .arg(local.x())
            .arg(local.y())
            .arg(winSize.width())
            .arg(winSize.height()),
        QJsonObject{{QStringLiteral("x"), local.x()},
                    {QStringLiteral("y"), local.y()},
                    {QStringLiteral("windowWidth"), winSize.width()},
                    {QStringLiteral("windowHeight"), winSize.height()}});
  }
  return local;
}

/// @brief Convert button string to InputSimulator::MouseButton enum.
InputSimulator::MouseButton parseMouseButton(const QString& buttonStr) {
  if (buttonStr == QStringLiteral("right"))
    return InputSimulator::MouseButton::Right;
  if (buttonStr == QStringLiteral("middle"))
    return InputSimulator::MouseButton::Middle;
  return InputSimulator::MouseButton::Left;
}

/// @brief Optionally capture a screenshot and add to result.
void maybeAddScreenshot(QJsonObject& result, const QJsonObject& params, const CuTarget& t) {
  if (!params[QStringLiteral("include_screenshot")].toBool(false))
    return;
  // The target may have gone away during the action (e.g. a click that closed
  // the window); skip rather than dereference a null target.
  if (!t.isWindow() && !t.widget)
    return;
  QByteArray base64 = t.isWindow() ? Screenshot::captureWindowLogical(t.window)
                                   : Screenshot::captureWindowLogical(t.widget);
  result[QStringLiteral("screenshot")] = QString::fromLatin1(base64);
}

/// @brief Dispatch a click (press+release) to a widget or window target.
/// @return The widget clicked, or null if it was a window -- or if the click destroyed it.
QPointer<QWidget> dispatchClick(const CuTarget& t, InputSimulator::MouseButton button, int x, int y,
                                bool sa, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
  if (t.isWindow()) {
    InputSimulator::mouseClick(t.window, button, resolveWindowLocal(t.window, x, y, sa), modifiers);
    return nullptr;
  }
  const auto r = resolveWindowCoordinate(t.widget, x, y, sa);
  // Guarded before the click: one that closes its dialog frees this widget, and
  // a guard taken afterwards would be built from a dangling pointer.
  const QPointer<QWidget> clicked(r.widget);
  InputSimulator::mouseClick(r.widget, button, r.localPos, modifiers);
  return clicked;
}

/// @brief Dispatch a double-click to a widget or window target.
void dispatchDoubleClick(const CuTarget& t, int x, int y, bool sa,
                         Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
  if (t.isWindow()) {
    InputSimulator::mouseDoubleClick(t.window, InputSimulator::MouseButton::Left,
                                     resolveWindowLocal(t.window, x, y, sa), modifiers);
  } else {
    auto r = resolveWindowCoordinate(t.widget, x, y, sa);
    InputSimulator::mouseDoubleClick(r.widget, InputSimulator::MouseButton::Left, r.localPos,
                                     modifiers);
  }
}

/// @brief Dispatch a mouse-button release to a widget or window target.
void dispatchRelease(const CuTarget& t, InputSimulator::MouseButton button, int x, int y, bool sa,
                     Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
  if (t.isWindow()) {
    InputSimulator::mouseRelease(t.window, button, resolveWindowLocal(t.window, x, y, sa),
                                 modifiers);
  } else {
    auto r = resolveWindowCoordinate(t.widget, x, y, sa);
    InputSimulator::mouseRelease(r.widget, button, r.localPos, modifiers);
  }
}

/// @brief Dispatch a scroll to a widget or window target.
void dispatchScroll(const CuTarget& t, int x, int y, bool sa, int dx, int dy,
                    Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
  if (t.isWindow()) {
    InputSimulator::scroll(t.window, resolveWindowLocal(t.window, x, y, sa), dx, dy, modifiers);
  } else {
    auto r = resolveWindowCoordinate(t.widget, x, y, sa);
    // QWheelEvent sent via QCoreApplication::sendEvent does not propagate from
    // a QScrollArea's content widget up to the viewport/QAbstractScrollArea.
    QWidget* scrollTarget = r.widget;
    QPoint scrollPos = r.localPos;
    for (QWidget* w = r.widget; w && w != t.widget; w = w->parentWidget()) {
      if (auto* area = qobject_cast<QAbstractScrollArea*>(w->parentWidget())) {
        if (area->viewport() == w) {
          scrollTarget = w;
          scrollPos = r.widget->mapTo(w, r.localPos);
          break;
        }
      }
    }
    InputSimulator::scroll(scrollTarget, scrollPos, dx, dy, modifiers);
  }
}

/// @brief Extract a required numeric integer parameter, throwing kInvalidParams if missing or
/// non-numeric.
int requireIntParam(const QJsonObject& params, const QString& key, const QString& method) {
  const QJsonValue val = params.value(key);
  if (val.isUndefined() || val.isNull() || !val.isDouble()) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Missing or non-numeric required parameter: %1").arg(key),
        QJsonObject{{QStringLiteral("method"), method}, {QStringLiteral("parameter"), key}});
  }
  return val.toInt();
}

/// @brief Get image dimensions from base64 PNG data.
QJsonObject imageWithDimensions(const QByteArray& base64) {
  QJsonObject result;
  result[QStringLiteral("image")] = QString::fromLatin1(base64);

  // Decode to get dimensions
  QByteArray raw = QByteArray::fromBase64(base64);
  QImage img;
  img.loadFromData(raw, "PNG");
  result[QStringLiteral("width")] = img.width();
  result[QStringLiteral("height")] = img.height();
  return result;
}

// Virtual cursor position tracking for CU mode.
// Set by coordinate-based actions (click, move, drag, etc.), read by cu.cursorPosition.
// Stored as screen-absolute (global) coordinates for consistency with QCursor::pos().
static QPoint s_lastSimulatedPosition(-1, -1);
static bool s_hasSimulatedPosition = false;

// Buttons held by cu.mouseDown and not yet released by cu.mouseUp. A move made while one is held
// is part of a drag, so it has to reach the app as a mouse event carrying that button: a bare
// cursor warp (or a move with no buttons) is a hover, and nothing in the app sees a drag.
//
// Widget events are sent straight to a widget, bypassing QApplication's implicit grab, so the
// grab is kept here by hand: the widget that took the first press gets every move, press and
// release until the last button comes up, wherever the pointer has got to, as with a real mouse.
struct HeldButtons {
  Qt::MouseButtons buttons = Qt::NoButton;
  QPointer<QWidget> grabber;
  bool grabbedWidget = false;  ///< The press went to a widget, not to a QWindow.
};
static HeldButtons s_held;

/// @brief The buttons still held. A grab whose widget has since been destroyed holds nothing.
Qt::MouseButtons heldButtons() {
  if (s_held.grabbedWidget && !s_held.grabber)
    s_held = HeldButtons{};
  return s_held.buttons;
}

/// @brief A CU point in the grabbing widget's own coordinates.
///
/// Not bounded by the window: a drag can leave it, and the grabber still has the mouse.
QPoint grabberLocal(QWidget* grabber, int x, int y, bool screenAbsolute) {
  return screenAbsolute ? grabber->mapFromGlobal(QPoint(x, y))
                        : grabber->mapFrom(grabber->window(), QPoint(x, y));
}

/// @brief Where a coordinate-based action lands on screen.
///
/// Called before the action runs: the action may destroy the window the
/// coordinates are relative to, and then there is nothing left to map them.
/// @param t The active target (for mapToGlobal when using window-relative coords).
/// @param x X coordinate as provided by the caller.
/// @param y Y coordinate as provided by the caller.
/// @param screenAbsolute If true, x/y are already screen-absolute.
QPoint simulatedGlobal(const CuTarget& t, int x, int y, bool screenAbsolute) {
  if (screenAbsolute) {
    return QPoint(x, y);
  }
  if (t.isWindow()) {
    return t.window->mapToGlobal(QPoint(x, y));
  }
  if (t.widget) {
    return t.widget->mapToGlobal(QPoint(x, y));
  }
  return QPoint(x, y);
}

/// @brief Record @p global as the virtual cursor position once an action has run.
void trackPosition(const QPoint& global) {
  s_lastSimulatedPosition = global;
  s_hasSimulatedPosition = true;
}

}  // anonymous namespace

// ============================================================================
// Constructor - register all method groups
// ============================================================================

ComputerUseModeApi::ComputerUseModeApi(JsonRpcHandler* handler, QObject* parent)
    : QObject(parent), m_handler(handler) {
  registerScreenshotMethods();
  registerMouseMethods();
  registerKeyboardMethods();
  registerScrollMethod();
  registerQueryMethods();
}

// ============================================================================
// Screenshot: cu.screenshot
// ============================================================================

void ComputerUseModeApi::registerScreenshotMethods() {
  m_handler->RegisterMethod(QStringLiteral("cu.screenshot"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    bool fullScreen = p[QStringLiteral("fullScreen")].toBool(false);
    bool physicalPixels = p[QStringLiteral("physicalPixels")].toBool(false);
    QJsonObject region = p[QStringLiteral("region")].toObject();

    QByteArray base64;
    if (fullScreen) {
      base64 =
          t.isWindow() ? Screenshot::captureScreen(t.window) : Screenshot::captureScreen(t.widget);
    } else if (!region.isEmpty()) {
      QRect rect(region[QStringLiteral("x")].toInt(), region[QStringLiteral("y")].toInt(),
                 region[QStringLiteral("width")].toInt(), region[QStringLiteral("height")].toInt());
      base64 = t.isWindow() ? Screenshot::captureRegion(t.window, rect)
                            : Screenshot::captureRegion(t.widget, rect);
    } else if (physicalPixels) {
      base64 =
          t.isWindow() ? Screenshot::captureWindow(t.window) : Screenshot::captureWindow(t.widget);
    } else {
      // Default: logical pixel capture (1:1 coordinate matching)
      base64 = t.isWindow() ? Screenshot::captureWindowLogical(t.window)
                            : Screenshot::captureWindowLogical(t.widget);
    }

    QJsonObject result = imageWithDimensions(base64);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });
}

// ============================================================================
// Mouse methods: cu.click, cu.rightClick, cu.middleClick, cu.doubleClick,
//                cu.mouseMove, cu.drag, cu.mouseDown, cu.mouseUp
// ============================================================================

void ComputerUseModeApi::registerMouseMethods() {
  // cu.click - click at coordinates with optional button
  m_handler->RegisterMethod(QStringLiteral("cu.click"), [this](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int x = requireIntParam(p, QStringLiteral("x"), QStringLiteral("cu.click"));
    int y = requireIntParam(p, QStringLiteral("y"), QStringLiteral("cu.click"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, x, y, screenAbsolute);
    int delayMs = p[QStringLiteral("delay_ms")].toInt(0);
    QString buttonStr = p[QStringLiteral("button")].toString(QStringLiteral("left"));

    if (delayMs > 0) {
      QThread::msleep(static_cast<unsigned long>(delayMs));
    }

    const Qt::KeyboardModifiers modifiers =
        ModifierParser::parse(p.value(QStringLiteral("modifiers")), QStringLiteral("cu.click"));
    const QPointer<QWidget> clickedWidget =
        dispatchClick(t, parseMouseButton(buttonStr), x, y, screenAbsolute, modifiers);
    if (buttonStr == QStringLiteral("left")) {
      m_lastKeyboardTarget = clickedWidget && clickedWidget->focusPolicy() != Qt::NoFocus
                                 ? clickedWidget.data()
                                 : nullptr;
    }

    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // cu.rightClick - right click at coordinates
  m_handler->RegisterMethod(QStringLiteral("cu.rightClick"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int x = requireIntParam(p, QStringLiteral("x"), QStringLiteral("cu.rightClick"));
    int y = requireIntParam(p, QStringLiteral("y"), QStringLiteral("cu.rightClick"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, x, y, screenAbsolute);
    int delayMs = p[QStringLiteral("delay_ms")].toInt(0);

    if (delayMs > 0) {
      QThread::msleep(static_cast<unsigned long>(delayMs));
    }

    const Qt::KeyboardModifiers modifiers = ModifierParser::parse(
        p.value(QStringLiteral("modifiers")), QStringLiteral("cu.rightClick"));
    dispatchClick(t, InputSimulator::MouseButton::Right, x, y, screenAbsolute, modifiers);

    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // cu.middleClick - middle click at coordinates
  m_handler->RegisterMethod(QStringLiteral("cu.middleClick"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int x = requireIntParam(p, QStringLiteral("x"), QStringLiteral("cu.middleClick"));
    int y = requireIntParam(p, QStringLiteral("y"), QStringLiteral("cu.middleClick"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, x, y, screenAbsolute);
    int delayMs = p[QStringLiteral("delay_ms")].toInt(0);

    if (delayMs > 0) {
      QThread::msleep(static_cast<unsigned long>(delayMs));
    }

    const Qt::KeyboardModifiers modifiers = ModifierParser::parse(
        p.value(QStringLiteral("modifiers")), QStringLiteral("cu.middleClick"));
    dispatchClick(t, InputSimulator::MouseButton::Middle, x, y, screenAbsolute, modifiers);

    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // cu.doubleClick - double click at coordinates
  m_handler->RegisterMethod(QStringLiteral("cu.doubleClick"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int x = requireIntParam(p, QStringLiteral("x"), QStringLiteral("cu.doubleClick"));
    int y = requireIntParam(p, QStringLiteral("y"), QStringLiteral("cu.doubleClick"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, x, y, screenAbsolute);
    int delayMs = p[QStringLiteral("delay_ms")].toInt(0);

    if (delayMs > 0) {
      QThread::msleep(static_cast<unsigned long>(delayMs));
    }

    const Qt::KeyboardModifiers modifiers = ModifierParser::parse(
        p.value(QStringLiteral("modifiers")), QStringLiteral("cu.doubleClick"));
    dispatchDoubleClick(t, x, y, screenAbsolute, modifiers);

    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // cu.mouseMove - move cursor to coordinates
  m_handler->RegisterMethod(QStringLiteral("cu.mouseMove"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int x = requireIntParam(p, QStringLiteral("x"), QStringLiteral("cu.mouseMove"));
    int y = requireIntParam(p, QStringLiteral("y"), QStringLiteral("cu.mouseMove"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, x, y, screenAbsolute);
    const Qt::KeyboardModifiers modifiers =
        ModifierParser::parse(p.value(QStringLiteral("modifiers")), QStringLiteral("cu.mouseMove"));

    if (const Qt::MouseButtons held = heldButtons(); held != Qt::NoButton) {
      if (QWidget* grabber = s_held.grabber) {
        InputSimulator::mouseMove(grabber, grabberLocal(grabber, x, y, screenAbsolute), held,
                                  modifiers);
      } else if (t.isWindow()) {
        InputSimulator::mouseMove(t.window, resolveWindowLocal(t.window, x, y, screenAbsolute),
                                  held, modifiers);
      } else {
        auto target = resolveWindowCoordinate(t.widget, x, y, screenAbsolute);
        InputSimulator::mouseMove(target.widget, target.localPos, held, modifiers);
      }
    } else if (screenAbsolute) {
      QCursor::setPos(QPoint(x, y));
    } else if (t.isWindow()) {
      InputSimulator::mouseMove(t.window, resolveWindowLocal(t.window, x, y, false), Qt::NoButton,
                                modifiers);
    } else {
      auto target = resolveWindowCoordinate(t.widget, x, y, false);
      InputSimulator::mouseMove(target.widget, target.localPos, Qt::NoButton, modifiers);
    }

    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // cu.drag - drag from start to end coordinates
  m_handler->RegisterMethod(QStringLiteral("cu.drag"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int startX = requireIntParam(p, QStringLiteral("startX"), QStringLiteral("cu.drag"));
    int startY = requireIntParam(p, QStringLiteral("startY"), QStringLiteral("cu.drag"));
    int endX = requireIntParam(p, QStringLiteral("endX"), QStringLiteral("cu.drag"));
    int endY = requireIntParam(p, QStringLiteral("endY"), QStringLiteral("cu.drag"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, endX, endY, screenAbsolute);
    const Qt::KeyboardModifiers modifiers =
        ModifierParser::parse(p.value(QStringLiteral("modifiers")), QStringLiteral("cu.drag"));

    if (t.isWindow()) {
      // resolveWindowLocal bounds-checks and maps screen-absolute coords.
      QPoint startPos = resolveWindowLocal(t.window, startX, startY, screenAbsolute);
      QPoint endPos = resolveWindowLocal(t.window, endX, endY, screenAbsolute);
      InputSimulator::mouseDrag(t.window, startPos, endPos, InputSimulator::MouseButton::Left,
                                modifiers);
    } else {
      QWidget* window = t.widget;
      QPoint startPos, endPos;
      if (screenAbsolute) {
        // Convert screen coords to window-relative for mouseDrag
        startPos = window->mapFromGlobal(QPoint(startX, startY));
        endPos = window->mapFromGlobal(QPoint(endX, endY));
      } else {
        startPos = QPoint(startX, startY);
        endPos = QPoint(endX, endY);
      }

      // Bounds-check both coordinates
      QSize winSize = window->size();
      auto checkBounds = [&](const QPoint& pt, const QString& label) {
        if (pt.x() < 0 || pt.y() < 0 || pt.x() >= winSize.width() || pt.y() >= winSize.height()) {
          throw JsonRpcException(
              ErrorCode::kCoordinateOutOfBounds,
              QStringLiteral("%1 coordinates (%2, %3) out of bounds for window size (%4 x %5)")
                  .arg(label)
                  .arg(pt.x())
                  .arg(pt.y())
                  .arg(winSize.width())
                  .arg(winSize.height()),
              QJsonObject{{QStringLiteral("x"), pt.x()},
                          {QStringLiteral("y"), pt.y()},
                          {QStringLiteral("which"), label}});
        }
      };
      checkBounds(startPos, QStringLiteral("start"));
      checkBounds(endPos, QStringLiteral("end"));

      QWidget* child = window->childAt(startPos);
      QWidget* target = child ? child : window;
      QPoint localStart = child ? child->mapFrom(window, startPos) : startPos;
      QPoint localEnd = child ? child->mapFrom(window, endPos) : endPos;
      InputSimulator::mouseDrag(target, localStart, localEnd, InputSimulator::MouseButton::Left,
                                modifiers);
    }

    // Track the END position (where the cursor ends up after drag)
    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // cu.mouseDown - press mouse button at coordinates
  m_handler->RegisterMethod(QStringLiteral("cu.mouseDown"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int x = requireIntParam(p, QStringLiteral("x"), QStringLiteral("cu.mouseDown"));
    int y = requireIntParam(p, QStringLiteral("y"), QStringLiteral("cu.mouseDown"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, x, y, screenAbsolute);
    QString buttonStr = p[QStringLiteral("button")].toString(QStringLiteral("left"));

    const Qt::KeyboardModifiers modifiers =
        ModifierParser::parse(p.value(QStringLiteral("modifiers")), QStringLiteral("cu.mouseDown"));
    const InputSimulator::MouseButton button = parseMouseButton(buttonStr);
    // Resolve (which can throw) before touching the held state, and record the press before
    // sending it: the send pumps the event loop, and a pipelined request may run inside it.
    if (heldButtons() != Qt::NoButton && s_held.grabber) {
      QPointer<QWidget> grabber = s_held.grabber;
      const QPoint local = grabberLocal(grabber, x, y, screenAbsolute);
      s_held.buttons |= InputSimulator::toQtButton(button);
      InputSimulator::mousePress(grabber, button, local, modifiers);
    } else if (t.isWindow()) {
      const QPoint local = resolveWindowLocal(t.window, x, y, screenAbsolute);
      s_held.buttons |= InputSimulator::toQtButton(button);
      InputSimulator::mousePress(t.window, button, local, modifiers);
    } else {
      const ResolvedTarget r = resolveWindowCoordinate(t.widget, x, y, screenAbsolute);
      if (s_held.buttons == Qt::NoButton)
        s_held = HeldButtons{Qt::NoButton, r.widget, true};
      s_held.buttons |= InputSimulator::toQtButton(button);
      InputSimulator::mousePress(r.widget, button, r.localPos, modifiers);
    }

    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // cu.mouseUp - release mouse button at coordinates
  m_handler->RegisterMethod(QStringLiteral("cu.mouseUp"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int x = requireIntParam(p, QStringLiteral("x"), QStringLiteral("cu.mouseUp"));
    int y = requireIntParam(p, QStringLiteral("y"), QStringLiteral("cu.mouseUp"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, x, y, screenAbsolute);
    QString buttonStr = p[QStringLiteral("button")].toString(QStringLiteral("left"));

    const Qt::KeyboardModifiers modifiers =
        ModifierParser::parse(p.value(QStringLiteral("modifiers")), QStringLiteral("cu.mouseUp"));
    const InputSimulator::MouseButton button = parseMouseButton(buttonStr);
    const Qt::MouseButton qtButton = InputSimulator::toQtButton(button);
    auto forgetButton = [qtButton]() {
      s_held.buttons &= ~Qt::MouseButtons(qtButton);
      if (s_held.buttons == Qt::NoButton)
        s_held = HeldButtons{};
    };
    if ((heldButtons() & qtButton) && s_held.grabber) {
      QPointer<QWidget> grabber = s_held.grabber;
      const QPoint local = grabberLocal(grabber, x, y, screenAbsolute);
      forgetButton();
      InputSimulator::mouseRelease(grabber, button, local, modifiers);
    } else {
      // Forget the button only once the release has gone out: an out-of-bounds point throws,
      // and the button is still down in the app.
      dispatchRelease(t, button, x, y, screenAbsolute, modifiers);
      forgetButton();
    }

    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });
}

// ============================================================================
// Keyboard methods: cu.type, cu.key
// ============================================================================

void ComputerUseModeApi::registerKeyboardMethods() {
  // cu.type - type text at focused widget
  m_handler->RegisterMethod(QStringLiteral("cu.type"), [this](const QString& params) -> QString {
    auto p = parseParams(params);
    QString text = p[QStringLiteral("text")].toString();

    if (text.isEmpty()) {
      throw JsonRpcException(JsonRpcError::kInvalidParams,
                             QStringLiteral("Missing required parameter: text"),
                             QJsonObject{{QStringLiteral("method"), QStringLiteral("cu.type")}});
    }

    // Widget apps route to the focused QWidget; pure Qt Quick apps have no
    // focus QWidget, so fall back to the active window (QQuickWindow forwards
    // key events to its focused item).
    // Guarded: typing can close what it types into (Return commits a dialog).
    const QPointer<QWidget> focusWidget =
        m_lastKeyboardTarget ? m_lastKeyboardTarget.data() : QApplication::focusWidget();
    CuTarget t;
    if (focusWidget) {
      t.widget = focusWidget->window();
      InputSimulator::sendText(focusWidget, text);
    } else {
      t = getActiveTarget();
      // getActiveTarget() resolves EITHER a QWidget (Widgets app) or a QWindow.
      // Testing only isWindow() discarded a perfectly good widget target and
      // failed the call — the state every app is in before anything is clicked.
      if (t.widget) {
        InputSimulator::sendText(t.widget, text);
      } else if (t.isWindow()) {
        InputSimulator::sendText(t.window, text);
      } else {
        throw JsonRpcException(
            ErrorCode::kNoFocusedWidget,
            QStringLiteral("No focusable target: the application has no active window and no "
                           "visible top-level widget"),
            QJsonObject{{QStringLiteral("hint"),
                         QStringLiteral("Show a window first, or give a specific widget focus "
                                        "with qt.methods.invoke {method: \"setFocus\"}")}});
      }
    }

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // cu.key - send key combination at focused widget
  m_handler->RegisterMethod(QStringLiteral("cu.key"), [this](const QString& params) -> QString {
    auto p = parseParams(params);
    QString keyStr = p[QStringLiteral("key")].toString();

    if (keyStr.isEmpty()) {
      throw JsonRpcException(JsonRpcError::kInvalidParams,
                             QStringLiteral("Missing required parameter: key"),
                             QJsonObject{{QStringLiteral("method"), QStringLiteral("cu.key")}});
    }

    KeyCombo combo = KeyNameMapper::parseKeyCombo(keyStr);
    if (combo.key == Qt::Key_unknown) {
      throw JsonRpcException(
          ErrorCode::kKeyParseError,
          QStringLiteral("Failed to parse key combination: %1").arg(keyStr),
          QJsonObject{{QStringLiteral("key"), keyStr},
                      {QStringLiteral("hint"),
                       QStringLiteral("Use named keys and '+' separators: ctrl+shift+s, meta+Plus, "
                                      "QuestionMark, Enter, ArrowUp, etc.")}});
    }

    // Widget apps route to the focused QWidget; pure Qt Quick apps fall back to
    // the active window (QQuickWindow forwards key events to its focused item).
    // Guarded: a key can close what it is sent to (Escape, or Enter on a dialog).
    const QPointer<QWidget> focusWidget =
        m_lastKeyboardTarget ? m_lastKeyboardTarget.data() : QApplication::focusWidget();
    CuTarget t;
    if (focusWidget) {
      const bool isTab = combo.key == Qt::Key_Tab || combo.key == Qt::Key_Backtab;
      const bool moveForward =
          combo.key != Qt::Key_Backtab && !(combo.modifiers & Qt::ShiftModifier);
      const QPointer<QWidget> tabTarget = isTab
                                              ? (moveForward ? focusWidget->nextInFocusChain()
                                                             : focusWidget->previousInFocusChain())
                                              : nullptr;
      t.widget = focusWidget->window();
      InputSimulator::sendKey(focusWidget, combo.key, combo.modifiers);
      QWidget* reportedFocus = QApplication::focusWidget();
      const bool reportedInputFocus = reportedFocus && reportedFocus != focusWidget &&
                                      reportedFocus->focusPolicy() != Qt::NoFocus &&
                                      reportedFocus->hasFocus();
      if (isTab && !reportedInputFocus && tabTarget && tabTarget != focusWidget) {
        tabTarget->setFocus();
        reportedFocus = QApplication::focusWidget();
        m_lastKeyboardTarget = reportedFocus ? reportedFocus : tabTarget.data();
      } else if (reportedFocus) {
        m_lastKeyboardTarget = reportedFocus;
      }
    } else {
      t = getActiveTarget();
      // Same as cu.type above: a resolved QWidget target is valid, and rejecting
      // it made every key-driven assertion fail until the caller happened to
      // click something first.
      if (t.widget) {
        InputSimulator::sendKey(t.widget, combo.key, combo.modifiers);
      } else if (t.isWindow()) {
        InputSimulator::sendKey(t.window, combo.key, combo.modifiers);
      } else {
        throw JsonRpcException(
            ErrorCode::kNoFocusedWidget,
            QStringLiteral("No focusable target: the application has no active window and no "
                           "visible top-level widget"),
            QJsonObject{{QStringLiteral("hint"),
                         QStringLiteral("Show a window first, or give a specific widget focus "
                                        "with qt.methods.invoke {method: \"setFocus\"}")}});
      }
    }

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });
}

// ============================================================================
// Scroll: cu.scroll
// ============================================================================

void ComputerUseModeApi::registerScrollMethod() {
  m_handler->RegisterMethod(QStringLiteral("cu.scroll"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    CuTarget t = getActiveTarget();

    int x = requireIntParam(p, QStringLiteral("x"), QStringLiteral("cu.scroll"));
    int y = requireIntParam(p, QStringLiteral("y"), QStringLiteral("cu.scroll"));
    bool screenAbsolute = p[QStringLiteral("screenAbsolute")].toBool(false);
    const QPoint cursor = simulatedGlobal(t, x, y, screenAbsolute);
    QString direction = p[QStringLiteral("direction")].toString();
    int amount = p[QStringLiteral("amount")].toInt(3);

    if (direction.isEmpty()) {
      throw JsonRpcException(JsonRpcError::kInvalidParams,
                             QStringLiteral("Missing required parameter: direction"),
                             QJsonObject{{QStringLiteral("method"), QStringLiteral("cu.scroll")}});
    }

    // Map direction to dx/dy
    // Positive dy = scroll up (content moves down) in Qt's angleDelta convention
    int dx = 0, dy = 0;
    if (direction == QStringLiteral("up")) {
      dy = amount;
    } else if (direction == QStringLiteral("down")) {
      dy = -amount;
    } else if (direction == QStringLiteral("left")) {
      dx = -amount;
    } else if (direction == QStringLiteral("right")) {
      dx = amount;
    } else {
      throw JsonRpcException(
          JsonRpcError::kInvalidParams,
          QStringLiteral("Invalid direction: %1 (expected: up, down, left, right)").arg(direction),
          QJsonObject{{QStringLiteral("direction"), direction},
                      {QStringLiteral("method"), QStringLiteral("cu.scroll")}});
    }

    const Qt::KeyboardModifiers modifiers =
        ModifierParser::parse(p.value(QStringLiteral("modifiers")), QStringLiteral("cu.scroll"));
    dispatchScroll(t, x, y, screenAbsolute, dx, dy, modifiers);

    trackPosition(cursor);

    QJsonObject result;
    result[QStringLiteral("success")] = true;
    maybeAddScreenshot(result, p, t);
    return envelopeToString(ResponseEnvelope::wrap(result));
  });
}

// ============================================================================
// Query: cu.cursorPosition
// ============================================================================

void ComputerUseModeApi::registerQueryMethods() {
  m_handler->RegisterMethod(
      QStringLiteral("cu.cursorPosition"), [](const QString& /*params*/) -> QString {
        QPoint globalPos;
        bool isVirtual = false;

        if (s_hasSimulatedPosition) {
          globalPos = s_lastSimulatedPosition;
          isVirtual = true;
        } else {
          globalPos = QCursor::pos();
        }

        CuTarget t = getActiveTarget();
        QPoint windowPos;
        QString widgetId;
        QString className;
        if (t.isWindow()) {
          windowPos = t.window->mapFromGlobal(globalPos);
          className = QString::fromUtf8(t.window->metaObject()->className());
        } else {
          windowPos = t.widget->mapFromGlobal(globalPos);
          widgetId = HitTest::widgetIdAt(globalPos);
          QWidget* widgetAtPos = QApplication::widgetAt(globalPos);
          if (widgetAtPos) {
            className = QString::fromUtf8(widgetAtPos->metaObject()->className());
          }
        }

        QJsonObject result;
        result[QStringLiteral("x")] = windowPos.x();
        result[QStringLiteral("y")] = windowPos.y();
        result[QStringLiteral("screenX")] = globalPos.x();
        result[QStringLiteral("screenY")] = globalPos.y();
        result[QStringLiteral("widgetId")] = widgetId;
        result[QStringLiteral("className")] = className;
        result[QStringLiteral("virtual")] = isVirtual;

        return envelopeToString(ResponseEnvelope::wrap(result));
      });
}

void ComputerUseModeApi::releaseHeldButtons() {
  const Qt::MouseButtons held = heldButtons();
  QPointer<QWidget> grabber = s_held.grabber;
  s_held = HeldButtons{};
  if (!grabber)
    return;
  const QPoint local =
      grabber->mapFromGlobal(s_hasSimulatedPosition ? s_lastSimulatedPosition : QCursor::pos());
  for (auto button : {InputSimulator::MouseButton::Left, InputSimulator::MouseButton::Right,
                      InputSimulator::MouseButton::Middle}) {
    if (grabber && (held & InputSimulator::toQtButton(button)))
      InputSimulator::mouseRelease(grabber, button, local);
  }
}

}  // namespace qtPilot
