// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#include "api/native_mode_api.h"

#include "api/error_codes.h"
#include "api/response_envelope.h"
#include "api/symbolic_name_map.h"
#include "core/compat_expected.h"
#include "core/object_registry.h"
#include "core/object_resolver.h"
#include "core/version.h"
#include "interaction/hit_test.h"
#include "interaction/input_simulator.h"
#include "interaction/item_targeting.h"
#include "interaction/modifier_parser.h"
#include "interaction/screenshot.h"
#include "interaction/touch_simulator.h"
#include "introspection/event_capture.h"
#include "introspection/meta_inspector.h"
#include "introspection/model_navigator.h"
#include "introspection/object_id.h"
#include "introspection/qml_inspector.h"
#include "introspection/signal_monitor.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QGraphicsObject>
#include <QGraphicsProxyWidget>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMenu>
#include <QPersistentModelIndex>
#include <QPointer>
#include <QScopeGuard>
#include <QSet>
#include <QThread>
#include <QTreeView>
#include <QWheelEvent>
#include <QWidget>
#include <QWindow>

#ifdef QTPILOT_HAS_QML
#include <QQuickItem>
#include <QQuickWindow>
#endif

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

/// @brief Monadic resolution of objectId parameter to QObject* using qtPilot::expected.
qtPilot::expected<QObject*, JsonRpcException> tryResolveObjectParam(const QJsonObject& params,
                                                                    const QString& methodName) {
  QString objectId = params[QStringLiteral("objectId")].toString();
  if (objectId.isEmpty()) {
    return qtPilot::unexpected(JsonRpcException(
        JsonRpcError::kInvalidParams, QStringLiteral("Missing required parameter: objectId"),
        QJsonObject{{QStringLiteral("method"), methodName}}));
  }

  return ObjectResolver::resolveExpected(objectId).transform_error(
      [&](const ObjectResolver::ResolveError& err) {
        return JsonRpcException(
            ErrorCode::kObjectNotFound, QStringLiteral("Object not found: %1").arg(err.id),
            QJsonObject{{QStringLiteral("objectId"), err.id},
                        {QStringLiteral("hint"),
                         QStringLiteral(
                             "Use qt.objects.search or qt.objects.tree to discover valid IDs")}});
      });
}

/// @brief Monadic resolution of objectId parameter to QAbstractItemModel* via .and_then().
qtPilot::expected<QAbstractItemModel*, JsonRpcException> tryResolveModelParam(
    const QJsonObject& params, const QString& methodName) {
  return tryResolveObjectParam(params, methodName)
      .and_then([&](QObject* obj) -> qtPilot::expected<QAbstractItemModel*, JsonRpcException> {
        return ModelNavigator::resolveModelExpected(obj).transform_error([&](const QString&) {
          QString objectId = params[QStringLiteral("objectId")].toString();
          return JsonRpcException(
              ErrorCode::kNotAModel,
              QStringLiteral("Object is not a model and does not have an associated model"),
              QJsonObject{{QStringLiteral("objectId"), objectId},
                          {QStringLiteral("hint"),
                           QStringLiteral("Use qt.models.list to discover available models")}});
        });
      });
}

/// @brief Monadic extraction of a required string parameter.
qtPilot::expected<QString, JsonRpcException> requireStringParam(const QJsonObject& params,
                                                                const QString& key,
                                                                const QString& methodName) {
  const QJsonValue val = params.value(key);
  if (!val.isString() || val.toString().isEmpty()) {
    return qtPilot::unexpected(JsonRpcException(
        JsonRpcError::kInvalidParams, QStringLiteral("Missing required parameter: %1").arg(key),
        QJsonObject{{QStringLiteral("method"), methodName}}));
  }
  return val.toString();
}

/// @brief Monadic extraction of a required JSON value parameter.
qtPilot::expected<QJsonValue, JsonRpcException> requireValueParam(const QJsonObject& params,
                                                                  const QString& key,
                                                                  const QString& methodName) {
  if (!params.contains(key)) {
    return qtPilot::unexpected(JsonRpcException(
        JsonRpcError::kInvalidParams, QStringLiteral("Missing required parameter: %1").arg(key),
        QJsonObject{{QStringLiteral("method"), methodName}}));
  }
  return params.value(key);
}

/// @brief Resolve objectId param to QObject*, throw JsonRpcException on failure.
QObject* resolveObjectParam(const QJsonObject& params, const QString& methodName) {
  auto res = tryResolveObjectParam(params, methodName);
  if (!res) {
    throw res.error();
  }
  return *res;
}

/// @brief What qt.ui.screenshot can capture: exactly one pointer is non-null.
struct ScreenshotTarget {
  QWidget* widget = nullptr;
#ifdef QTPILOT_HAS_QUICK_CAPTURE
  QQuickWindow* quickWindow = nullptr;
  QQuickItem* item = nullptr;
#endif
};

#ifdef QTPILOT_HAS_QUICK_CAPTURE
/// @brief Reject a Quick item that would capture nothing, saying why.
///
/// Checked here rather than left to the capture: a hidden or empty item still
/// crops to *something* -- the background where it would be, or a zero-pixel
/// image -- which reads as a successful screenshot of the wrong thing.
qtPilot::expected<QQuickItem*, JsonRpcException> requireCapturableItem(QQuickItem* item,
                                                                       const QString& objectId) {
  auto notCapturable = [&](const QString& why) {
    return qtPilot::unexpected(JsonRpcException(
        ErrorCode::kWidgetNotVisible, QStringLiteral("Qt Quick item %1: %2").arg(why, objectId),
        QJsonObject{{QStringLiteral("objectId"), objectId},
                    {QStringLiteral("width"), item->width()},
                    {QStringLiteral("height"), item->height()}}));
  };
  if (!item->window()) {
    return notCapturable(QStringLiteral("is not on a window (not rendered)"));
  }
  if (!item->isVisible()) {
    return notCapturable(QStringLiteral("is not visible"));
  }
  if (item->width() <= 0 || item->height() <= 0) {
    return notCapturable(QStringLiteral("has zero size"));
  }
  return item;
}
#endif

/// @brief Monadic resolution of objectId to something qt.ui.screenshot can capture.
qtPilot::expected<ScreenshotTarget, JsonRpcException> tryResolveScreenshotTarget(
    const QJsonObject& params, const QString& methodName) {
  const QString objectId = params[QStringLiteral("objectId")].toString();
  return tryResolveObjectParam(params, methodName)
      .and_then([&](QObject* obj) -> qtPilot::expected<ScreenshotTarget, JsonRpcException> {
        if (auto* widget = qobject_cast<QWidget*>(obj)) {
          return ScreenshotTarget{.widget = widget};
        }
#ifdef QTPILOT_HAS_QUICK_CAPTURE
        if (auto* quickWindow = qobject_cast<QQuickWindow*>(obj)) {
          return ScreenshotTarget{.quickWindow = quickWindow};
        }
        if (auto* item = qobject_cast<QQuickItem*>(obj)) {
          return requireCapturableItem(item, objectId).transform([](QQuickItem* capturable) {
            return ScreenshotTarget{.item = capturable};
          });
        }
#elif defined(QTPILOT_HAS_QML)
        if (qobject_cast<QQuickWindow*>(obj) || qobject_cast<QQuickItem*>(obj)) {
          return qtPilot::unexpected(JsonRpcException(
              ErrorCode::kObjectNotWidget,
              QStringLiteral("Qt Quick screenshots need Qt 6; this probe is built with Qt %1: %2")
                  .arg(QString::fromLatin1(qVersion()), objectId),
              QJsonObject{{QStringLiteral("objectId"), objectId},
                          {QStringLiteral("className"),
                           QString::fromUtf8(obj->metaObject()->className())}}));
        }
#endif
        return qtPilot::unexpected(JsonRpcException(
            ErrorCode::kObjectNotWidget,
            QStringLiteral("Object is not a widget, Qt Quick window, or Qt Quick item: %1")
                .arg(objectId),
            QJsonObject{
                {QStringLiteral("objectId"), objectId},
                {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}}));
      });
}

/// @brief Resolve an optional view id param to a QGraphicsView*.
///
/// Absent means "no preference"; present but unusable is a caller error worth
/// reporting rather than silently ignoring.
///
/// The distinction matters more than it looks. toString() yields an empty
/// QString for a number, a bool, null, an object and an array alike, so
/// collapsing "absent" with "present but not a string" would let a mistyped id
/// silently select a different code path -- in qt.ui.hitTest, one that reads
/// x/y in an entirely different coordinate space and answers confidently about
/// the wrong object.
QGraphicsView* resolveViewParam(const QJsonObject& params, const QString& key,
                                const QString& methodName) {
  const QJsonValue raw = params.value(key);
  if (raw.isUndefined() || raw.isNull()) {
    return nullptr;
  }
  if (!raw.isString() || raw.toString().isEmpty()) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Parameter '%1' must be a non-empty object id string").arg(key),
        QJsonObject{{QStringLiteral("method"), methodName},
                    {key, raw},
                    {QStringLiteral("hint"),
                     QStringLiteral("Use qt.objects.search to discover a QGraphicsView id")}});
  }
  const QString viewId = raw.toString();

  QObject* obj = ObjectResolver::resolve(viewId);
  if (!obj) {
    throw JsonRpcException(ErrorCode::kObjectNotFound,
                           QStringLiteral("Object not found: %1").arg(viewId),
                           QJsonObject{{QStringLiteral("method"), methodName}, {key, viewId}});
  }

  auto* view = qobject_cast<QGraphicsView*>(obj);
  if (!view) {
    throw JsonRpcException(ErrorCode::kNotGraphicsView,
                           QStringLiteral("Object is not a QGraphicsView: %1").arg(viewId),
                           QJsonObject{{QStringLiteral("method"), methodName},
                                       {key, viewId},
                                       {QStringLiteral("className"),
                                        QString::fromUtf8(obj->metaObject()->className())}});
  }
  return view;
}

/// @brief Read a required numeric coordinate from params.
///
/// QJsonValue::toInt() returns 0 for an absent key, a string, a bool, a
/// non-whole double and an out-of-range integer alike. Viewport (0, 0) is the
/// top-left of a rendered scene and very often holds a real item, so silently
/// defaulting turns a malformed request into a confident wrong answer instead
/// of an error. Fractional values are legitimate -- the geometry this API hands
/// back is fractional by design -- so they are rounded, not truncated.
double requireCoordinate(const QJsonObject& params, const QString& key, const QString& methodName) {
  const QJsonValue raw = params.value(key);
  if (!raw.isDouble()) {
    throw JsonRpcException(JsonRpcError::kInvalidParams,
                           QStringLiteral("Parameter '%1' must be a number").arg(key),
                           QJsonObject{{QStringLiteral("method"), methodName}, {key, raw}});
  }
  return raw.toDouble();
}

InputSimulator::MouseButton parseMouseButton(const QString& button) {
  if (button == QStringLiteral("right"))
    return InputSimulator::MouseButton::Right;
  if (button == QStringLiteral("middle"))
    return InputSimulator::MouseButton::Middle;
  return InputSimulator::MouseButton::Left;
}

QGraphicsView* resolveGraphicsItemView(QGraphicsObject* item, QGraphicsView* requestedView,
                                       const QString& methodName) {
  QGraphicsScene* scene = item->scene();
  if (!scene) {
    throw JsonRpcException(
        ErrorCode::kObjectNotFound, QStringLiteral("Graphics item is not in a scene"),
        QJsonObject{{QStringLiteral("method"), methodName},
                    {QStringLiteral("objectId"), ObjectRegistry::instance()->objectId(item)}});
  }

  if (requestedView) {
    if (scene->views().contains(requestedView)) {
      return requestedView;
    }

    QJsonArray candidates;
    const QList<QGraphicsView*> sceneViews = scene->views();
    for (QGraphicsView* view : sceneViews) {
      candidates.append(ObjectRegistry::instance()->objectId(view));
    }
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("viewObjectId does not render this item's scene"),
        QJsonObject{{QStringLiteral("method"), methodName}, {QStringLiteral("views"), candidates}});
  }

  const QList<QGraphicsView*> sceneViews = scene->views();
  for (QGraphicsView* view : sceneViews) {
    if (view && view->isVisible()) {
      return view;
    }
  }
  for (QGraphicsView* view : sceneViews) {
    if (view) {
      return view;
    }
  }

  throw JsonRpcException(ErrorCode::kObjectNotFound,
                         QStringLiteral("Graphics item has no rendering QGraphicsView"),
                         QJsonObject{{QStringLiteral("method"), methodName}});
}

void queueWidgetClick(QWidget* widget, InputSimulator::MouseButton button, const QPoint& point,
                      bool doubleClick, Qt::KeyboardModifiers modifiers) {
  QPointer<QWidget> safeWidget(widget);
  QMetaObject::invokeMethod(
      widget,
      [safeWidget, button, point, doubleClick, modifiers]() {
        if (!safeWidget) {
          return;
        }
        if (doubleClick) {
          InputSimulator::mouseDoubleClick(safeWidget, button, point, modifiers);
        } else {
          InputSimulator::mouseClick(safeWidget, button, point, modifiers);
        }
      },
      Qt::QueuedConnection);
}

#ifdef QTPILOT_HAS_QML
void queueWindowClick(QWindow* window, InputSimulator::MouseButton button, const QPoint& point,
                      bool doubleClick, Qt::KeyboardModifiers modifiers) {
  QPointer<QWindow> safeWindow(window);
  QMetaObject::invokeMethod(
      window,
      [safeWindow, button, point, doubleClick, modifiers]() {
        if (!safeWindow) {
          return;
        }
        if (doubleClick) {
          InputSimulator::mouseDoubleClick(safeWindow, button, point, modifiers);
        } else {
          InputSimulator::mouseClick(safeWindow, button, point, modifiers);
        }
      },
      Qt::QueuedConnection);
}
#endif

QJsonObject handleUiClickLike(const QJsonObject& params, const QString& methodName,
                              bool doubleClick) {
  QObject* obj = resolveObjectParam(params, methodName);
  const QString objectId = params[QStringLiteral("objectId")].toString();
  const InputSimulator::MouseButton button =
      parseMouseButton(params[QStringLiteral("button")].toString(QStringLiteral("left")));
  const Qt::KeyboardModifiers modifiers =
      ModifierParser::parse(params.value(QStringLiteral("modifiers")), methodName);

  if (auto* item = qobject_cast<QGraphicsObject*>(obj)) {
    QGraphicsView* requestedView =
        resolveViewParam(params, QStringLiteral("viewObjectId"), methodName);
    QGraphicsView* view = resolveGraphicsItemView(item, requestedView, methodName);
    const ItemTargeting::Target target = ItemTargeting::resolve(item, view, params, methodName);
    const QPoint point = target.viewportPoint;
    if (!QRect(QPoint(0, 0), view->viewport()->size()).contains(point)) {
      throw JsonRpcException(
          ErrorCode::kCoordinateOutOfBounds,
          QStringLiteral("Graphics item click point is outside the view viewport"),
          QJsonObject{{QStringLiteral("method"), methodName},
                      {QStringLiteral("objectId"), objectId},
                      {QStringLiteral("viewObjectId"), ObjectRegistry::instance()->objectId(view)},
                      {QStringLiteral("x"), point.x()},
                      {QStringLiteral("y"), point.y()}});
    }

    queueWidgetClick(view->viewport(), button, point, doubleClick, modifiers);
    return QJsonObject{{QStringLiteral("ok"), true},
                       {QStringLiteral("deferred"), true},
                       {QStringLiteral("target"), QStringLiteral("graphicsItem")},
                       {QStringLiteral("adjusted"), target.adjusted},
                       {QStringLiteral("viewObjectId"), ObjectRegistry::instance()->objectId(view)},
                       {QStringLiteral("position"), QJsonObject{{QStringLiteral("x"), point.x()},
                                                                {QStringLiteral("y"), point.y()}}}};
  }

#ifdef QTPILOT_HAS_QML
  if (auto* item = qobject_cast<QQuickItem*>(obj)) {
    QQuickWindow* w = item->window();
    if (!w) {
      throw JsonRpcException(
          ErrorCode::kWidgetNotVisible,
          QStringLiteral("QQuickItem is not on a window (not rendered): %1").arg(objectId),
          QJsonObject{{QStringLiteral("objectId"), objectId}});
    }
    QPoint point;
    const QJsonValue rawPosition = params.value(QStringLiteral("position"));
    if (!rawPosition.isUndefined() && !rawPosition.isNull()) {
      if (!rawPosition.isObject()) {
        throw JsonRpcException(
            JsonRpcError::kInvalidParams,
            QStringLiteral("Parameter 'position' must be an object with numeric x/y fields"),
            QJsonObject{{QStringLiteral("method"), methodName},
                        {QStringLiteral("position"), rawPosition}});
      }
      const QJsonObject position = rawPosition.toObject();
      point = QPoint(qRound(requireCoordinate(position, QStringLiteral("x"), methodName)),
                     qRound(requireCoordinate(position, QStringLiteral("y"), methodName)));
    } else {
      point = QPoint(qRound(item->width() / 2.0), qRound(item->height() / 2.0));
    }
    const QPoint scenePos = item->mapToScene(QPointF(point)).toPoint();
    queueWindowClick(w, button, scenePos, doubleClick, modifiers);
    return QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("deferred"), true}};
  }
#endif

  auto* widget = qobject_cast<QWidget*>(obj);
  if (!widget) {
    throw JsonRpcException(
        ErrorCode::kObjectNotWidget, QStringLiteral("Object is not a widget: %1").arg(objectId),
        QJsonObject{
            {QStringLiteral("objectId"), objectId},
            {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}});
  }

  QPoint point;
  const QJsonValue rawPosition = params.value(QStringLiteral("position"));
  if (!rawPosition.isUndefined() && !rawPosition.isNull()) {
    if (!rawPosition.isObject()) {
      throw JsonRpcException(
          JsonRpcError::kInvalidParams,
          QStringLiteral("Parameter 'position' must be an object with numeric x/y fields"),
          QJsonObject{{QStringLiteral("method"), methodName},
                      {QStringLiteral("position"), rawPosition}});
    }
    const QJsonObject position = rawPosition.toObject();
    point = QPoint(qRound(requireCoordinate(position, QStringLiteral("x"), methodName)),
                   qRound(requireCoordinate(position, QStringLiteral("y"), methodName)));
  }

  queueWidgetClick(widget, button, point, doubleClick, modifiers);
  return QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("deferred"), true}};
}

/// @brief The context menu currently on screen, or nullptr.
///
/// A popped-up QMenu is the active popup widget; when several are stacked (a
/// submenu over its parent) the active one is the innermost, which is what a
/// caller is looking at.
QMenu* activeContextMenu() {
  if (auto* popup = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
    return popup;
  }
  const QWidgetList widgets = QApplication::topLevelWidgets();
  for (QWidget* widget : widgets) {
    if (auto* menu = qobject_cast<QMenu*>(widget)) {
      if (menu->isVisible()) {
        return menu;
      }
    }
  }
  return nullptr;
}

/// @brief The open menu, or a structured "nothing is open" error.
/// @brief An optional boolean parameter: @p fallback when absent, an error when
/// present but not a boolean. A string "false" read as true would be the worst
/// kind of wrong for a switch like 'deferred'.
bool optionalBool(const QJsonObject& params, const QString& key, bool fallback,
                  const QString& method) {
  const QJsonValue value = params.value(key);
  if (value.isUndefined() || value.isNull()) {
    return fallback;
  }
  if (!value.isBool()) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams, QStringLiteral("Parameter '%1' must be a boolean").arg(key),
        QJsonObject{{QStringLiteral("method"), method}, {QStringLiteral("parameter"), key}});
  }
  return value.toBool();
}

QMenu* requireActiveMenu(const QString& methodName) {
  QMenu* menu = activeContextMenu();
  if (!menu) {
    throw JsonRpcException(ErrorCode::kNoActiveMenu, QStringLiteral("No context menu is open"),
                           QJsonObject{{QStringLiteral("method"), methodName}});
  }
  return menu;
}

/// @brief How many submenus deep qt.ui.activeMenu describes, and a walk descends.
constexpr int kMaxMenuDepth = 8;

/// @brief The menu at the top of the chain of open menus that @p menu belongs to.
///
/// A client lists paths from the root, but the innermost open popup is a
/// submenu whenever one is open -- by hovering, or by a walk left half done.
QMenu* rootMenuOf(QMenu* menu) {
  for (int depth = 0; depth < kMaxMenuDepth; ++depth) {
    QMenu* opener = nullptr;
    const QWidgetList windows = QApplication::topLevelWidgets();
    for (QWidget* window : windows) {
      auto* candidate = qobject_cast<QMenu*>(window);
      if (candidate && candidate != menu && candidate->isVisible() &&
          candidate->actions().contains(menu->menuAction())) {
        opener = candidate;
        break;
      }
    }
    if (!opener) {
      return menu;
    }
    menu = opener;
  }
  return menu;
}

/// @brief Describe a menu's entries in the order they are shown, submenus nested.
///
/// Each entry that can be chosen carries its label path: the labels, as they
/// read, from the root menu down to it. An objectId names one QAction, and a menu
/// rebuilt on every right-click has new ones each time; a path names the entry
/// and survives that. Hidden and unlabelled entries get no path -- a path that
/// could never be chosen would only mislead. A submenu already on the way down,
/// or too deep, is marked truncated rather than described again.
QJsonArray describeMenuItems(QMenu* menu, const QJsonArray& parentPath, QSet<QMenu*>& ancestors) {
  QJsonArray items;
  const QList<QAction*> actions = menu->actions();
  for (QAction* action : actions) {
    QJsonObject entry;
    entry[QStringLiteral("text")] = action->text();
    entry[QStringLiteral("enabled")] = action->isEnabled();
    entry[QStringLiteral("visible")] = action->isVisible();
    entry[QStringLiteral("checkable")] = action->isCheckable();
    entry[QStringLiteral("checked")] = action->isChecked();
    entry[QStringLiteral("separator")] = action->isSeparator();
    entry[QStringLiteral("hasSubmenu")] = action->menu() != nullptr;
    entry[QStringLiteral("objectId")] = ObjectRegistry::instance()->objectId(action);

    const QString label = normalizeLabel(action->text());
    if (!action->isSeparator() && action->isVisible() && !label.isEmpty()) {
      QJsonArray path = parentPath;
      path.append(label);
      entry[QStringLiteral("path")] = path;
      if (QMenu* submenu = action->menu()) {
        if (ancestors.contains(submenu) || ancestors.size() >= kMaxMenuDepth) {
          entry[QStringLiteral("truncated")] = true;
        } else {
          ancestors.insert(submenu);
          entry[QStringLiteral("items")] = describeMenuItems(submenu, path, ancestors);
          ancestors.remove(submenu);
        }
      }
    }
    items.append(entry);
  }
  return items;
}

/// @brief Run @p prepared on @p obj from the event loop, after this request returns.
///
/// Queued on @p obj itself, so Qt discards the call if @p obj is destroyed first.
/// Errors cannot reach the caller any more; they are logged.
void queueInvocation(QObject* obj, PreparedInvocation prepared) {
  QMetaObject::invokeMethod(
      obj,
      [obj, prepared = std::move(prepared)]() {
        const auto outcome = prepared.invoke(obj);
        if (!outcome) {
          qWarning().noquote() << "[qtPilot] deferred qt.methods.invoke did not run:"
                               << outcome.error().message;
        }
      },
      Qt::QueuedConnection);
}

/// @brief Post a context-menu event to @p widget at @p point.
///
/// Posted rather than sent: a handler that answers with QMenu::exec() spins its
/// own event loop and would not return until the menu closed, with the RPC
/// handler -- which runs on the GUI thread -- still inside the call.
void queueContextMenuEvent(QWidget* widget, const QPoint& point) {
  QPointer<QWidget> safeWidget(widget);
  QMetaObject::invokeMethod(
      widget,
      [safeWidget, point]() {
        if (!safeWidget) {
          return;
        }
        QContextMenuEvent event(QContextMenuEvent::Mouse, point, safeWidget->mapToGlobal(point));
        QCoreApplication::sendEvent(safeWidget, &event);
      },
      Qt::QueuedConnection);
}

QJsonObject handleUiContextMenu(const QJsonObject& params) {
  const QString kMethod = QStringLiteral("qt.ui.contextMenu");
  QObject* obj = resolveObjectParam(params, kMethod);
  const QString objectId = params[QStringLiteral("objectId")].toString();

  if (auto* item = qobject_cast<QGraphicsObject*>(obj)) {
    QGraphicsView* requestedView =
        resolveViewParam(params, QStringLiteral("viewObjectId"), kMethod);
    QGraphicsView* view = resolveGraphicsItemView(item, requestedView, kMethod);
    const ItemTargeting::Target target = ItemTargeting::resolve(item, view, params, kMethod);

    queueContextMenuEvent(view->viewport(), target.viewportPoint);
    return QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("deferred"), true},
        {QStringLiteral("target"), QStringLiteral("graphicsItem")},
        {QStringLiteral("adjusted"), target.adjusted},
        {QStringLiteral("viewObjectId"), ObjectRegistry::instance()->objectId(view)},
        {QStringLiteral("position"), QJsonObject{{QStringLiteral("x"), target.viewportPoint.x()},
                                                 {QStringLiteral("y"), target.viewportPoint.y()}}}};
  }

  auto* widget = qobject_cast<QWidget*>(obj);
  if (!widget) {
    throw JsonRpcException(
        ErrorCode::kObjectNotWidget, QStringLiteral("Object is not a widget: %1").arg(objectId),
        QJsonObject{
            {QStringLiteral("objectId"), objectId},
            {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}});
  }

  QPoint point = widget->rect().center();
  const QJsonValue rawPosition = params.value(QStringLiteral("position"));
  if (rawPosition.isObject()) {
    const QJsonObject position = rawPosition.toObject();
    point = QPoint(qRound(requireCoordinate(position, QStringLiteral("x"), kMethod)),
                   qRound(requireCoordinate(position, QStringLiteral("y"), kMethod)));
  }

  queueContextMenuEvent(widget, point);
  return QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("deferred"), true}};
}

QJsonObject handleUiActiveMenu() {
  QMenu* menu = rootMenuOf(requireActiveMenu(QStringLiteral("qt.ui.activeMenu")));
  QSet<QMenu*> ancestors{menu};
  return QJsonObject{{QStringLiteral("objectId"), ObjectRegistry::instance()->objectId(menu)},
                     {QStringLiteral("title"), menu->title()},
                     {QStringLiteral("items"), describeMenuItems(menu, QJsonArray(), ancestors)}};
}

/// @brief Choose @p action in @p menu the way a user does: make it the current
/// entry and press Return.
///
/// Not QAction::trigger(). That fires the action's triggered() signal, but the
/// menu itself never learns an entry was chosen, so a QMenu::exec() caller --
/// the usual way to run a context menu -- gets nullptr back and does nothing.
void chooseMenuEntry(QMenu* menu, QAction* action) {
  menu->setActiveAction(action);
  QKeyEvent press(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
  QCoreApplication::sendEvent(menu, &press);
}

/// @brief Why no single entry of a menu answers to a label.
struct MenuEntryError {
  int code;
  QString message;
  QJsonObject data;
};

/// @brief Whether an entry labelled @p label answers to what a caller typed.
///
/// The caller is told to write labels as they read, so the normalized label is
/// compared with the text as given: "Save && Close" reads "Save & Close", and
/// normalizing the caller's text too would drop its '&'. Raw markup ("&Delete")
/// is still accepted, as a caller may have copied it from a listing.
bool labelAnswersTo(const QString& label, const QString& typed) {
  return normalizeLabel(label) == typed || label == typed ||
         normalizeLabel(label) == normalizeLabel(typed);
}

/// @brief The one enabled, visible entry of @p menu that answers to @p typed.
qtPilot::expected<QAction*, MenuEntryError> findMenuEntry(QMenu* menu, const QString& typed) {
  QJsonArray offered;
  QList<QAction*> matches;
  const QList<QAction*> actions = menu->actions();
  for (QAction* action : actions) {
    // A hidden entry is not in the menu as far as a user is concerned.
    if (action->isSeparator() || !action->isVisible()) {
      continue;
    }
    offered.append(normalizeLabel(action->text()));
    if (labelAnswersTo(action->text(), typed)) {
      matches.append(action);
    }
  }
  if (matches.isEmpty()) {
    return qtPilot::unexpected(MenuEntryError{
        ErrorCode::kMenuItemNotFound, QStringLiteral("No menu item labelled '%1'").arg(typed),
        QJsonObject{{QStringLiteral("text"), typed}, {QStringLiteral("offered"), offered}}});
  }

  QList<QAction*> enabled;
  std::copy_if(matches.cbegin(), matches.cend(), std::back_inserter(enabled),
               [](QAction* action) { return action->isEnabled(); });
  if (enabled.isEmpty()) {
    return qtPilot::unexpected(MenuEntryError{
        ErrorCode::kMenuItemNotFound, QStringLiteral("Menu item '%1' is disabled").arg(typed),
        QJsonObject{{QStringLiteral("text"), typed}}});
  }
  if (enabled.size() > 1) {
    QJsonArray candidates;
    for (QAction* action : std::as_const(enabled)) {
      candidates.append(action->text());
    }
    return qtPilot::unexpected(MenuEntryError{
        JsonRpcError::kInvalidParams,
        QStringLiteral("%1 enabled menu items read '%2'").arg(enabled.size()).arg(typed),
        QJsonObject{{QStringLiteral("text"), typed}, {QStringLiteral("candidates"), candidates}}});
  }
  return enabled.front();
}

/// @brief Find the entry for one step of a label path, and check its shape: every
/// step but the last must open a submenu, and the last must not.
qtPilot::expected<QAction*, MenuEntryError> findPathStep(QMenu* menu, const QStringList& path,
                                                         int depth) {
  const QString& label = path.at(depth);
  const bool last = depth + 1 == path.size();
  return findMenuEntry(menu, label)
      .and_then([&](QAction* action) -> qtPilot::expected<QAction*, MenuEntryError> {
        if (last && action->menu()) {
          // Choosing it would only open the submenu.
          return qtPilot::unexpected(MenuEntryError{
              JsonRpcError::kInvalidParams,
              QStringLiteral("Menu item '%1' opens a submenu; a path must end on an entry")
                  .arg(label),
              QJsonObject{{QStringLiteral("text"), label}}});
        }
        if (!last && !action->menu()) {
          return qtPilot::unexpected(
              MenuEntryError{ErrorCode::kMenuItemNotFound,
                             QStringLiteral("Menu item '%1' does not open a submenu").arg(label),
                             QJsonObject{{QStringLiteral("text"), label}}});
        }
        return action;
      })
      .transform_error([&](MenuEntryError err) {
        err.data[QStringLiteral("depth")] = depth;
        err.data[QStringLiteral("path")] = QJsonArray::fromStringList(path);
        return err;
      });
}

/// @brief The entry a label path chose.
struct ChosenEntry {
  QString text;
  QString objectId;
};

/// @brief Walk @p path from @p root as a user would, and choose its last entry.
///
/// One step at a time: each label is looked up only once the submenu holding it
/// has opened, because applications fill submenus as they open ("Recent files",
/// "Open with") and may rebuild them each time. Menu animation is off for the
/// walk: an animated submenu is only marked visible until the animation ends,
/// so choosing in it would leave the root menu open.
qtPilot::expected<ChosenEntry, MenuEntryError> walkMenuPath(QMenu* root, const QStringList& path) {
  const bool animated = QApplication::isEffectEnabled(Qt::UI_AnimateMenu);
  QApplication::setEffectEnabled(Qt::UI_AnimateMenu, false);
  const auto restoreAnimation =
      qScopeGuard([animated] { QApplication::setEffectEnabled(Qt::UI_AnimateMenu, animated); });

  QMenu* menu = root;
  for (int depth = 0; depth < path.size(); ++depth) {
    const auto step = findPathStep(menu, path, depth);
    if (!step) {
      return qtPilot::unexpected(step.error());
    }
    QAction* action = *step;
    if (depth + 1 == path.size()) {
      // Describe the entry before choosing it: choosing runs application code,
      // which may destroy the menu and every action in it.
      ChosenEntry chosen{action->text(), ObjectRegistry::instance()->objectId(action)};
      chooseMenuEntry(menu, action);
      return chosen;
    }
    QMenu* submenu = action->menu();
    menu->setActiveAction(action);  // opens it, as hovering does
    if (!submenu->isVisible()) {
      return qtPilot::unexpected(
          MenuEntryError{ErrorCode::kMenuItemNotFound,
                         QStringLiteral("Submenu '%1' did not open").arg(path.at(depth)),
                         QJsonObject{{QStringLiteral("depth"), depth},
                                     {QStringLiteral("path"), QJsonArray::fromStringList(path)}}});
    }
    menu = submenu;
  }
  return qtPilot::unexpected(MenuEntryError{JsonRpcError::kInvalidParams,
                                            QStringLiteral("A menu path needs at least one label"),
                                            QJsonObject()});
}

/// @brief The label path a request names: 'path', or 'text' for a one-label path.
QStringList requireMenuPath(const QJsonObject& params, const QString& method) {
  auto present = [&](const QString& key) {
    const QJsonValue value = params.value(key);
    return !value.isUndefined() && !value.isNull();
  };
  auto invalid = [&](const QString& message) {
    return JsonRpcException(JsonRpcError::kInvalidParams, message,
                            QJsonObject{{QStringLiteral("method"), method}});
  };
  if (present(QStringLiteral("text")) == present(QStringLiteral("path"))) {
    throw invalid(QStringLiteral("Exactly one of 'text' or 'path' is required"));
  }
  if (present(QStringLiteral("text"))) {
    const QString text = params.value(QStringLiteral("text")).toString();
    if (text.isEmpty()) {
      throw invalid(QStringLiteral("Parameter 'text' must be a non-empty label"));
    }
    return {text};
  }
  if (!params.value(QStringLiteral("path")).isArray()) {
    throw invalid(QStringLiteral("Parameter 'path' must be an array of labels"));
  }
  QStringList path;
  const QJsonArray labels = params.value(QStringLiteral("path")).toArray();
  for (const QJsonValue& label : labels) {
    if (!label.isString() || label.toString().isEmpty()) {
      throw invalid(QStringLiteral("Parameter 'path' must be an array of non-empty labels"));
    }
    path.append(label.toString());
  }
  if (path.isEmpty() || path.size() > kMaxMenuDepth + 1) {
    throw invalid(
        QStringLiteral("Parameter 'path' must hold 1 to %1 labels").arg(kMaxMenuDepth + 1));
  }
  return path;
}

QJsonObject handleUiActivateMenuItem(const QJsonObject& params) {
  const QString kMethod = QStringLiteral("qt.ui.activateMenuItem");
  const QStringList path = requireMenuPath(params, kMethod);
  // Deferred unless asked otherwise: choosing an entry runs application code,
  // and a modal dialog opened from it would re-enter the request's dispatch.
  const bool deferred = optionalBool(params, QStringLiteral("deferred"), true, kMethod);
  QMenu* root = rootMenuOf(requireActiveMenu(kMethod));

  auto toException = [&](MenuEntryError err) {
    err.data[QStringLiteral("method")] = kMethod;
    return JsonRpcException(err.code, err.message, err.data);
  };

  QJsonObject reply{{QStringLiteral("ok"), true},
                    {QStringLiteral("path"), QJsonArray::fromStringList(path)},
                    {QStringLiteral("deferred"), deferred}};
  if (!deferred) {
    const auto chosen = walkMenuPath(root, path);
    if (!chosen) {
      throw toException(chosen.error());
    }
    reply[QStringLiteral("text")] = chosen->text;
    reply[QStringLiteral("objectId")] = chosen->objectId;
    return reply;
  }

  // Check what can be checked now, so a mistake reaches this caller: the first
  // step. Deeper steps may not exist until their submenus open.
  const auto first = findPathStep(root, path, 0);
  if (!first) {
    throw toException(first.error());
  }
  if (path.size() == 1) {
    reply[QStringLiteral("text")] = (*first)->text();
    reply[QStringLiteral("objectId")] = ObjectRegistry::instance()->objectId(*first);
  }

  // The walk re-resolves every step when it runs: things may have moved on since
  // this reply, and a user can only choose an enabled entry of a menu that is open.
  QPointer<QMenu> safeRoot(root);
  QMetaObject::invokeMethod(
      root,
      [safeRoot, path]() {
        const QString label = path.join(QStringLiteral(" > "));
        const auto outcome =
            safeRoot && safeRoot->isVisible()
                ? walkMenuPath(safeRoot, path)
                : qtPilot::expected<ChosenEntry, MenuEntryError>(
                      qtPilot::unexpect,
                      MenuEntryError{
                          ErrorCode::kMenuItemNotFound,
                          QStringLiteral("the menu for '%1' is no longer open").arg(label),
                          QJsonObject()});
        if (!outcome) {
          qWarning().noquote() << "[qtPilot] deferred qt.ui.activateMenuItem did not run:"
                               << outcome.error().message;
        }
      },
      Qt::QueuedConnection);
  return reply;
}

/// qt.ui.sendKeys with route "windowSystem": focus @p obj, then deliver to its window as the
/// platform plugin does (InputSimulator::sendKeyThroughWindowSystem). A window (a QWindow, a
/// QQuickWindow, a top-level widget) is not refocused: the key goes to what has focus there.
QJsonObject sendKeysThroughWindowSystem(QObject* obj, const QString& objectId,
                                        const QJsonObject& params, const QString& text,
                                        const QString& sequence, Qt::KeyboardModifiers modifiers) {
  QWindow* window = nullptr;
  if (auto* graphicsItem = qobject_cast<QGraphicsObject*>(obj)) {
    QGraphicsView* requestedView =
        resolveViewParam(params, QStringLiteral("viewObjectId"), QStringLiteral("qt.ui.sendKeys"));
    QGraphicsView* view =
        resolveGraphicsItemView(graphicsItem, requestedView, QStringLiteral("qt.ui.sendKeys"));
    graphicsItem->setFocus(Qt::OtherFocusReason);
    view->viewport()->setFocus(Qt::OtherFocusReason);
    window = view->window()->windowHandle();
  }
#ifdef QTPILOT_HAS_QML
  else if (auto* quickItem = qobject_cast<QQuickItem*>(obj)) {
    quickItem->forceActiveFocus();
    window = quickItem->window();
  }
#endif
  else if (auto* widget = qobject_cast<QWidget*>(obj)) {
    // A window keeps its focus, as a keyboard's key goes to whatever has it there.
    if (!widget->isWindow()) {
      widget->setFocus(Qt::OtherFocusReason);
    }
    window = widget->window()->windowHandle();
  } else if (auto* targetWindow = qobject_cast<QWindow*>(obj)) {
    window = targetWindow;
  } else if (obj) {
    throw JsonRpcException(
        ErrorCode::kObjectNotWidget,
        QStringLiteral("Object is not a widget, window, or item: %1").arg(objectId),
        QJsonObject{
            {QStringLiteral("objectId"), objectId},
            {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}});
  }
  if (!window) {
    throw JsonRpcException(
        ErrorCode::kWidgetNotVisible,
        QStringLiteral("No window to deliver keys to for %1 (not shown?)").arg(objectId),
        QJsonObject{{QStringLiteral("objectId"), objectId}});
  }
  // The text can close its window (Return or Escape on a dialog): the sequence must not follow.
  const QPointer<QWindow> guard(window);
  QJsonObject reply{{QStringLiteral("ok"), true},
                    {QStringLiteral("route"), QStringLiteral("windowSystem")}};
  const auto destroyedDuring = [&reply](const char* step) {
    reply[QStringLiteral("targetDestroyed")] = true;
    reply[QStringLiteral("destroyedDuring")] = QString::fromLatin1(step);
    return reply;
  };
  if (!text.isEmpty()) {
    InputSimulator::sendTextThroughWindowSystem(guard, text, modifiers);
    if (!guard)
      return destroyedDuring("sendText");
  }
  if (!sequence.isEmpty()) {
    InputSimulator::sendKeySequenceThroughWindowSystem(guard, sequence);
    if (!guard)
      return destroyedDuring("sendKeySequence");
  }
  return reply;
}

/// Whether @p window is @p ancestor or opened from it (a dialog's own child window).
bool isOrBelongsTo(const QWindow* window, const QWindow* ancestor) {
  for (; window; window = window->parent(QWindow::IncludeTransients)) {
    if (window == ancestor) {
      return true;
    }
  }
  return false;
}

/// Where a keyboard's key would go with nothing named: the modal window when one blocks the focus
/// window (an app that isn't in front never hears that its dialog took the keyboard), else the
/// focus window, else the first visible top-level window.
QWindow* keyboardWindow() {
  QWindow* focus = QGuiApplication::focusWindow();
  QWindow* modal = QGuiApplication::modalWindow();
  if (modal && !isOrBelongsTo(focus, modal)) {
    return modal;
  }
  if (focus) {
    return focus;
  }
  const auto windows = QGuiApplication::topLevelWindows();
  const auto shown = std::find_if(windows.cbegin(), windows.cend(),
                                  [](const QWindow* w) { return w->isVisible(); });
  return shown == windows.cend() ? nullptr : *shown;
}

QJsonObject handleUiSendKeys(const QJsonObject& params) {
  // "direct" (the default) hands the target a QKeyEvent. "windowSystem" focuses the target and
  // delivers the key as the platform plugin does, through the ShortcutOverride round and the
  // shortcut map, so shortcut routing can be checked without the OS posting keys.
  const QString route = params.value(QStringLiteral("route")).toString(QStringLiteral("direct"));
  if (route != QLatin1String("direct") && route != QLatin1String("windowSystem")) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Unknown route '%1': use 'direct' or 'windowSystem'").arg(route),
        QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.ui.sendKeys")},
                    {QStringLiteral("route"), route}});
  }
  const bool throughWindowSystem = route == QLatin1String("windowSystem");

  // Route "windowSystem" takes no target, as a keyboard's key: it goes where the app's focus is.
  // The registration reads objectId with a non-const operator[], so an absent id arrives as null.
  QObject* obj =
      !throughWindowSystem || !params.value(QStringLiteral("objectId")).toString().isEmpty()
          ? resolveObjectParam(params, QStringLiteral("qt.ui.sendKeys"))
          : keyboardWindow();
  const QString objectId = params[QStringLiteral("objectId")].toString();
  const QString text = params[QStringLiteral("text")].toString();
  const QString sequence = params[QStringLiteral("sequence")].toString();
  const QJsonValue rawModifiers = params.value(QStringLiteral("modifiers"));

  // A sequence already spells its own modifiers ("Ctrl+S"), so accepting both
  // would leave two sources for one thing and no obvious winner. Refusing the
  // combination keeps the caller's intent unambiguous.
  if (!sequence.isEmpty() && !rawModifiers.isUndefined() && !rawModifiers.isNull()) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Parameters 'sequence' and 'modifiers' cannot be combined; spell the "
                       "modifiers inside the sequence, or use 'text' with 'modifiers'"),
        QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.ui.sendKeys")},
                    {QStringLiteral("sequence"), sequence},
                    {QStringLiteral("modifiers"), rawModifiers}});
  }

  const Qt::KeyboardModifiers modifiers =
      ModifierParser::parse(rawModifiers, QStringLiteral("qt.ui.sendKeys"));

  if (throughWindowSystem) {
    return sendKeysThroughWindowSystem(obj, objectId, params, text, sequence, modifiers);
  }

  // Typing runs application code that may destroy the target: Return commits
  // an in-place editor that then disposes of itself. Each branch holds its
  // target in a guard and stops at the first step that killed it, reporting
  // which one, instead of sending the key sequence to freed memory.
  const auto destroyedDuring = [](QJsonObject reply, const char* step) {
    reply[QStringLiteral("targetDestroyed")] = true;
    reply[QStringLiteral("destroyedDuring")] = QString::fromLatin1(step);
    return reply;
  };

  if (auto* item = qobject_cast<QGraphicsObject*>(obj)) {
    QGraphicsView* requestedView =
        resolveViewParam(params, QStringLiteral("viewObjectId"), QStringLiteral("qt.ui.sendKeys"));
    const QPointer<QGraphicsView> view(
        resolveGraphicsItemView(item, requestedView, QStringLiteral("qt.ui.sendKeys")));
    const QJsonObject reply{{QStringLiteral("ok"), true},
                            {QStringLiteral("target"), QStringLiteral("graphicsItem")}};
    item->setFocus(Qt::OtherFocusReason);
    view->viewport()->setFocus(Qt::OtherFocusReason);
    if (!text.isEmpty()) {
      InputSimulator::sendText(view->viewport(), text, modifiers);
      if (!view)
        return destroyedDuring(reply, "sendText");
    }
    if (!sequence.isEmpty()) {
      InputSimulator::sendKeySequence(view->viewport(), sequence);
      if (!view)
        return destroyedDuring(reply, "sendKeySequence");
    }
    QJsonObject alive = reply;
    alive[QStringLiteral("viewObjectId")] = ObjectRegistry::instance()->objectId(view);
    return alive;
  }

#ifdef QTPILOT_HAS_QML
  if (auto* item = qobject_cast<QQuickItem*>(obj)) {
    QQuickWindow* w = item->window();
    if (!w) {
      throw JsonRpcException(
          ErrorCode::kWidgetNotVisible,
          QStringLiteral("QQuickItem is not on a window (not rendered): %1").arg(objectId),
          QJsonObject{{QStringLiteral("objectId"), objectId}});
    }
    item->forceActiveFocus();
    const QPointer<QQuickWindow> window(w);
    const QJsonObject reply{{QStringLiteral("ok"), true},
                            {QStringLiteral("target"), QStringLiteral("quickItem")}};
    if (!text.isEmpty()) {
      InputSimulator::sendText(window, text, modifiers);
      if (!window)
        return destroyedDuring(reply, "sendText");
    }
    if (!sequence.isEmpty()) {
      InputSimulator::sendKeySequence(window, sequence);
      if (!window)
        return destroyedDuring(reply, "sendKeySequence");
    }
    return reply;
  }
#endif

  auto* widget = qobject_cast<QWidget*>(obj);
  if (!widget) {
    throw JsonRpcException(
        ErrorCode::kObjectNotWidget, QStringLiteral("Object is not a widget: %1").arg(objectId),
        QJsonObject{
            {QStringLiteral("objectId"), objectId},
            {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}});
  }

  const QPointer<QWidget> target(widget);
  const QJsonObject reply{{QStringLiteral("ok"), true}};
  if (!text.isEmpty()) {
    InputSimulator::sendText(target, text, modifiers);
    if (!target)
      return destroyedDuring(reply, "sendText");
  }
  if (!sequence.isEmpty()) {
    InputSimulator::sendKeySequence(target, sequence);
    if (!target)
      return destroyedDuring(reply, "sendKeySequence");
  }
  return reply;
}

/// @brief A widget point, walked out through any QGraphicsProxyWidget that embeds it.
struct RoutedPoint {
  QWidget* widget = nullptr;  ///< The widget a real pointer event at this point would reach first.
  QPointF point;              ///< @p point in that widget's coordinates, unrounded.
  QJsonArray chain;           ///< Object ids from the starting widget out to @ref widget.
  bool reachable = true;      ///< False when a proxy on the way is clipped or covered there.
};

/// @p point in @p from mapped into @p to, unrounded. Qt 5 widgets map whole pixels only, but
/// widget-to-widget mapping is a pure translation, so the fraction carries over unchanged.
QPointF mapToUnrounded(const QWidget* from, const QWidget* to, const QPointF& point) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
  return from->mapTo(to, point);
#else
  return point + QPointF(from->mapTo(to, QPoint(0, 0)));
#endif
}

/// @p point in @p widget mapped to global coordinates, unrounded (see mapToUnrounded).
QPointF mapToGlobalUnrounded(const QWidget* widget, const QPointF& point) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
  return widget->mapToGlobal(point);
#else
  return point + QPointF(widget->mapToGlobal(QPoint(0, 0)));
#endif
}

/// @brief Follow @p point in @p widget out to the outermost widget it is drawn in.
///
/// A widget embedded in a scene through QGraphicsProxyWidget is not where the
/// window system delivers pointer input: the event reaches the viewport of the
/// view drawing that scene, and the application routes it inward from there
/// (often by its own hit-testing). Delivering to the embedded widget directly
/// would skip that routing, which is usually what a caller is trying to test.
RoutedPoint routeThroughProxies(QWidget* widget, QPointF point,
                                QGraphicsView* requestedView = nullptr) {
  RoutedPoint routed{widget, point, QJsonArray{ObjectRegistry::instance()->objectId(widget)}};
  // Nesting is shallow in practice; the bound only guards against a cycle.
  for (int depth = 0; depth < 16; ++depth) {
    QWidget* top = routed.widget->window();
    QGraphicsProxyWidget* proxy = top ? top->graphicsProxyWidget() : nullptr;
    if (!proxy || !proxy->scene()) {
      break;
    }
    QGraphicsView* outer = nullptr;
    const QList<QGraphicsView*> views = proxy->scene()->views();
    if (requestedView && depth == 0) {
      if (!views.contains(requestedView)) {
        QJsonArray candidates;
        for (QGraphicsView* view : views) {
          candidates.append(ObjectRegistry::instance()->objectId(view));
        }
        throw JsonRpcException(JsonRpcError::kInvalidParams,
                               QStringLiteral("viewObjectId does not render this item's scene"),
                               QJsonObject{{QStringLiteral("views"), candidates}});
      }
      outer = requestedView;
    } else {
      for (QGraphicsView* view : views) {
        if (view && view->isVisible()) {
          outer = view;
          break;
        }
      }
    }
    if (!outer) {
      break;
    }
    const QPointF scenePoint = proxy->mapToScene(mapToUnrounded(routed.widget, top, routed.point));
    // Kept unrounded: a high-resolution pointer lands between whole pixels.
    const QPointF outerPoint = outer->viewportTransform().map(scenePoint);
    // The proxy must be what a pointer there reaches: not clipped away by a parent
    // item, and not covered by another item drawn over it.
    const QList<QGraphicsItem*> under = outer->items(outerPoint.toPoint());
    routed.reachable = routed.reachable && !under.isEmpty() && under.first() == proxy;
    routed.widget = outer->viewport();
    routed.point = outerPoint;
    routed.chain.append(ObjectRegistry::instance()->objectId(outer));
  }
  return routed;
}

QPoint optionalDelta(const QJsonObject& params, const QString& key, const QString& methodName) {
  const QJsonValue raw = params.value(key);
  if (raw.isUndefined() || raw.isNull()) {
    return {};
  }
  if (!raw.isObject()) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Parameter '%1' must be an object with numeric x/y fields").arg(key),
        QJsonObject{{QStringLiteral("method"), methodName}, {key, raw}});
  }
  const QJsonObject delta = raw.toObject();
  return QPoint(qRound(requireCoordinate(delta, QStringLiteral("x"), methodName)),
                qRound(requireCoordinate(delta, QStringLiteral("y"), methodName)));
}

// A press held by qt.ui.mouseDown until qt.ui.mouseUp. Moves and the release go to the same
// viewport as the press, whatever lies under the pointer by then: that is what a real drag does,
// because the widget that took the press keeps the mouse until the button is released.
struct HeldMouse {
  QPointer<QWidget> target;
  QPoint origin;
  QPoint last;
  InputSimulator::MouseButton button = InputSimulator::MouseButton::Left;
};
static HeldMouse s_heldMouse;

/// Whether @p key is present, i.e. neither absent nor null.
bool hasParam(const QJsonObject& params, const QString& key) {
  const QJsonValue raw = params.value(key);
  return !raw.isUndefined() && !raw.isNull();
}

/// The point a held gesture moves to: the press point plus ``delta`` (viewport pixels).
QPoint heldMousePoint(const QJsonObject& params, const QString& methodName, bool deltaRequired) {
  const QString key = QStringLiteral("delta");
  if (!hasParam(params, key)) {
    if (deltaRequired) {
      throw JsonRpcException(
          JsonRpcError::kInvalidParams,
          QStringLiteral("Parameter 'delta' ({x, y} pixels from the press) is required"),
          QJsonObject{{QStringLiteral("method"), methodName}});
    }
    return s_heldMouse.last;
  }
  return s_heldMouse.origin + optionalDelta(params, key, methodName);
}

void requireHeldMouse(const QString& methodName) {
  if (!s_heldMouse.target) {
    throw JsonRpcException(JsonRpcError::kInvalidParams,
                           QStringLiteral("No mouse button is held: call qt.ui.mouseDown first"),
                           QJsonObject{{QStringLiteral("method"), methodName}});
  }
}

QJsonObject heldMouseResult(const QPoint& point) {
  return QJsonObject{{QStringLiteral("ok"), true},
                     {QStringLiteral("deferred"), true},
                     {QStringLiteral("position"), QJsonObject{{QStringLiteral("x"), point.x()},
                                                              {QStringLiteral("y"), point.y()}}}};
}

/// qt.ui.mouseDown: press and hold a button on a graphics item or widget. Queued, like qt.ui.click.
QJsonObject handleUiMouseDown(const QJsonObject& params) {
  const QString methodName = QStringLiteral("qt.ui.mouseDown");
  if (s_heldMouse.target) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("A mouse button is already held: call qt.ui.mouseUp first"),
        QJsonObject{{QStringLiteral("method"), methodName}});
  }
  QObject* obj = resolveObjectParam(params, methodName);
  const InputSimulator::MouseButton button =
      parseMouseButton(params[QStringLiteral("button")].toString(QStringLiteral("left")));
  const Qt::KeyboardModifiers modifiers =
      ModifierParser::parse(params.value(QStringLiteral("modifiers")), methodName);

  QWidget* target = nullptr;
  QPoint point;
  if (auto* item = qobject_cast<QGraphicsObject*>(obj)) {
    QGraphicsView* requestedView =
        resolveViewParam(params, QStringLiteral("viewObjectId"), methodName);
    QGraphicsView* view = resolveGraphicsItemView(item, requestedView, methodName);
    point = ItemTargeting::resolve(item, view, params, methodName).viewportPoint;
    if (!QRect(QPoint(0, 0), view->viewport()->size()).contains(point)) {
      throw JsonRpcException(
          ErrorCode::kCoordinateOutOfBounds,
          QStringLiteral("Graphics item press point is outside the view viewport"),
          QJsonObject{{QStringLiteral("method"), methodName},
                      {QStringLiteral("x"), point.x()},
                      {QStringLiteral("y"), point.y()}});
    }
    target = view->viewport();
  } else if (auto* widget = qobject_cast<QWidget*>(obj)) {
    const QString key = QStringLiteral("position");
    point =
        hasParam(params, key) ? optionalDelta(params, key, methodName) : widget->rect().center();
    target = widget;
  } else {
    throw JsonRpcException(ErrorCode::kObjectNotWidget,
                           QStringLiteral("qt.ui.mouseDown needs a widget or a graphics item"),
                           QJsonObject{{QStringLiteral("method"), methodName}});
  }

  s_heldMouse = HeldMouse{target, point, point, button};
  QPointer<QWidget> safe(target);
  QMetaObject::invokeMethod(
      target,
      [safe, button, point, modifiers]() {
        if (safe)
          InputSimulator::mousePress(safe, button, point, modifiers);
      },
      Qt::QueuedConnection);
  QJsonObject result = heldMouseResult(point);
  result[QStringLiteral("targetObjectId")] = ObjectRegistry::instance()->objectId(target);
  return result;
}

/// qt.ui.mouseMove: move the held pointer to the press point plus ``delta``, button still down.
QJsonObject handleUiMouseMove(const QJsonObject& params) {
  const QString methodName = QStringLiteral("qt.ui.mouseMove");
  requireHeldMouse(methodName);
  const QPoint point = heldMousePoint(params, methodName, true);
  const Qt::KeyboardModifiers modifiers =
      ModifierParser::parse(params.value(QStringLiteral("modifiers")), methodName);
  const Qt::MouseButtons buttons = InputSimulator::toQtButton(s_heldMouse.button);
  s_heldMouse.last = point;
  QPointer<QWidget> safe(s_heldMouse.target);
  QMetaObject::invokeMethod(
      s_heldMouse.target.data(),
      [safe, point, buttons, modifiers]() {
        if (safe)
          InputSimulator::mouseMove(safe, point, buttons, modifiers);
      },
      Qt::QueuedConnection);
  return heldMouseResult(point);
}

/// qt.ui.mouseUp: release the held button, at ``delta`` if given, else where the pointer last was.
QJsonObject handleUiMouseUp(const QJsonObject& params) {
  const QString methodName = QStringLiteral("qt.ui.mouseUp");
  requireHeldMouse(methodName);
  const QPoint point = heldMousePoint(params, methodName, false);
  const Qt::KeyboardModifiers modifiers =
      ModifierParser::parse(params.value(QStringLiteral("modifiers")), methodName);
  const InputSimulator::MouseButton button = s_heldMouse.button;
  QPointer<QWidget> safe(s_heldMouse.target);
  s_heldMouse = HeldMouse{};
  if (safe) {
    QMetaObject::invokeMethod(
        safe.data(),
        [safe, button, point, modifiers]() {
          if (safe)
            InputSimulator::mouseRelease(safe, button, point, modifiers);
        },
        Qt::QueuedConnection);
  }
  return heldMouseResult(point);
}

#ifdef QTPILOT_HAS_TOUCH
/// @brief Where qt.ui.touch puts its fingers: a window, a map from the target's
/// coordinates into it, and an optional QGraphicsView when routed through a scene.
struct TouchSurface {
  QWindow* window = nullptr;
  std::function<QPointF(const QPointF&)> toWindow;
  QGraphicsView* view = nullptr;
};

TouchSurface resolveTouchSurface(QObject* obj, const QString& objectId, const QJsonObject& params,
                                 const QString& methodName) {
  QGraphicsView* requestedView =
      resolveViewParam(params, QStringLiteral("viewObjectId"), methodName);

  if (auto* item = qobject_cast<QGraphicsObject*>(obj)) {
    QGraphicsView* view = resolveGraphicsItemView(item, requestedView, methodName);
    QWidget* viewport = view->viewport();
    const RoutedPoint probe = routeThroughProxies(viewport, QPointF(0, 0));
    QWidget* outerTop = probe.widget ? probe.widget->window() : nullptr;
    if (!view->isVisible() || !outerTop || !outerTop->windowHandle()) {
      throw JsonRpcException(
          ErrorCode::kWidgetNotVisible,
          QStringLiteral("Graphics view is not shown on a window: %1").arg(objectId),
          QJsonObject{{QStringLiteral("method"), methodName},
                      {QStringLiteral("objectId"), objectId}});
    }
    QPointer<QGraphicsObject> safeItem(item);
    QPointer<QGraphicsView> safeView(view);
    return TouchSurface{
        outerTop->windowHandle(),
        [safeItem, safeView](const QPointF& point) {
          if (!safeItem || !safeView || !safeView->viewport()) {
            return point;
          }
          const QPointF viewportPoint =
              safeView->viewportTransform().map(safeItem->mapToScene(point));
          const RoutedPoint routed = routeThroughProxies(safeView->viewport(), viewportPoint);
          QWidget* top = routed.widget ? routed.widget->window() : nullptr;
          return top ? mapToUnrounded(routed.widget, top, routed.point) : routed.point;
        },
        view};
  }
#ifdef QTPILOT_HAS_QML
  if (auto* item = qobject_cast<QQuickItem*>(obj)) {
    if (!item->window()) {
      throw JsonRpcException(
          ErrorCode::kWidgetNotVisible,
          QStringLiteral("QQuickItem is not on a window (not rendered): %1").arg(objectId),
          QJsonObject{{QStringLiteral("method"), methodName},
                      {QStringLiteral("objectId"), objectId}});
    }
    if (!item->isVisible()) {
      throw JsonRpcException(ErrorCode::kWidgetNotVisible,
                             QStringLiteral("QQuickItem is not visible: %1").arg(objectId),
                             QJsonObject{{QStringLiteral("method"), methodName},
                                         {QStringLiteral("objectId"), objectId}});
    }
    if (!item->isEnabled()) {
      throw JsonRpcException(ErrorCode::kWidgetNotEnabled,
                             QStringLiteral("QQuickItem is not enabled: %1").arg(objectId),
                             QJsonObject{{QStringLiteral("method"), methodName},
                                         {QStringLiteral("objectId"), objectId}});
    }
    QPointer<QQuickItem> safe(item);
    return TouchSurface{
        item->window(),
        [safe](const QPointF& point) { return safe ? safe->mapToScene(point) : point; }, nullptr};
  }
#endif
  if (auto* window = qobject_cast<QWindow*>(obj)) {
    return TouchSurface{window, [](const QPointF& point) { return point; }, nullptr};
  }
  if (auto* widget = qobject_cast<QWidget*>(obj)) {
    const RoutedPoint probe = routeThroughProxies(widget, QPointF(0, 0), requestedView);
    QWidget* outerTop = probe.widget ? probe.widget->window() : nullptr;
    if (!widget->isVisible() || !outerTop || !outerTop->windowHandle()) {
      throw JsonRpcException(ErrorCode::kWidgetNotVisible,
                             QStringLiteral("Widget is not shown on a window: %1").arg(objectId),
                             QJsonObject{{QStringLiteral("method"), methodName},
                                         {QStringLiteral("objectId"), objectId}});
    }
    QPointer<QWidget> safe(widget);
    QPointer<QGraphicsView> safeView(requestedView);
    return TouchSurface{outerTop->windowHandle(),
                        [safe, safeView](const QPointF& point) {
                          if (!safe) {
                            return point;
                          }
                          const RoutedPoint routed = routeThroughProxies(safe, point, safeView);
                          QWidget* top = routed.widget ? routed.widget->window() : nullptr;
                          return top ? mapToUnrounded(routed.widget, top, routed.point)
                                     : routed.point;
                        },
                        nullptr};
  }
  throw JsonRpcException(
      ErrorCode::kObjectNotWidget,
      QStringLiteral("qt.ui.touch needs a Qt Quick item, a window or a widget: %1").arg(objectId),
      QJsonObject{
          {QStringLiteral("method"), methodName},
          {QStringLiteral("objectId"), objectId},
          {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}});
}

/// @brief The fingers of a qt.ui.touch frame, validated: distinct integer ids and numeric x/y.
QList<TouchFinger> parseTouchFingers(const QJsonObject& params, const TouchSurface& surface,
                                     const QString& methodName) {
  const QJsonValue raw = params.value(QStringLiteral("points"));
  if (!raw.isArray()) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Parameter 'points' must be an array of {id, x, y}: the fingers down "
                       "after this frame, [] to lift them all"),
        QJsonObject{{QStringLiteral("method"), methodName}, {QStringLiteral("points"), raw}});
  }
  QList<TouchFinger> fingers;
  QSet<int> ids;
  for (const QJsonValue& value : raw.toArray()) {
    const QJsonObject point = value.toObject();
    const QJsonValue id = point.value(QStringLiteral("id"));
    const double idNumber = id.toDouble(-1);
    if (!value.isObject() || !id.isDouble() || idNumber < 0 || idNumber != std::floor(idNumber)) {
      throw JsonRpcException(
          JsonRpcError::kInvalidParams,
          QStringLiteral("Each point needs a non-negative integer 'id'"),
          QJsonObject{{QStringLiteral("method"), methodName}, {QStringLiteral("point"), value}});
    }
    const int fingerId = static_cast<int>(idNumber);
    if (ids.contains(fingerId)) {
      throw JsonRpcException(
          JsonRpcError::kInvalidParams,
          QStringLiteral("Finger %1 appears twice in one frame").arg(fingerId),
          QJsonObject{{QStringLiteral("method"), methodName}, {QStringLiteral("id"), fingerId}});
    }
    ids.insert(fingerId);
    const QPointF local(requireCoordinate(point, QStringLiteral("x"), methodName),
                        requireCoordinate(point, QStringLiteral("y"), methodName));
    fingers.append(TouchFinger{.id = fingerId, .windowPosition = surface.toWindow(local)});
  }
  return fingers;
}

QJsonArray serializeTouchReports(const QList<TouchReport>& reports) {
  QJsonArray touches;
  for (const TouchReport& report : reports) {
    touches.append(QJsonObject{{QStringLiteral("id"), report.id},
                               {QStringLiteral("state"), report.state},
                               {QStringLiteral("x"), report.windowPosition.x()},
                               {QStringLiteral("y"), report.windowPosition.y()}});
  }
  return touches;
}

/// qt.ui.touch: one frame of touchscreen input -- the fingers down after it.
QJsonObject handleUiTouch(const QJsonObject& params) {
  const QString methodName = QStringLiteral("qt.ui.touch");
  const bool dryRun = params.value(QStringLiteral("dryRun")).toBool(false);
  const bool cancel = params.value(QStringLiteral("cancel")).toBool(false);

  QObject* obj = resolveObjectParam(params, methodName);
  const QString objectId = params[QStringLiteral("objectId")].toString();
  const TouchSurface surface = resolveTouchSurface(obj, objectId, params, methodName);

  if (cancel) {
    QWindow* reportWindow =
        TouchSimulator::isHeld() ? TouchSimulator::heldWindow() : surface.window;
    const QList<TouchReport> reports =
        dryRun ? (TouchSimulator::isHeld() ? TouchSimulator::plan({}) : QList<TouchReport>{})
               : TouchSimulator::cancel();
    QJsonObject result{
        {QStringLiteral("ok"), true},
        {QStringLiteral("deferred"), !dryRun && !reports.isEmpty()},
        {QStringLiteral("dryRun"), dryRun},
        {QStringLiteral("canceled"), true},
        {QStringLiteral("windowObjectId"), ObjectRegistry::instance()->objectId(reportWindow)},
        {QStringLiteral("touches"), serializeTouchReports(reports)}};
    if (surface.view) {
      result[QStringLiteral("viewObjectId")] = ObjectRegistry::instance()->objectId(surface.view);
    }
    return result;
  }

  const QList<TouchFinger> fingers = parseTouchFingers(params, surface, methodName);

  if (!TouchSimulator::isHeld() && fingers.isEmpty()) {
    throw JsonRpcException(JsonRpcError::kInvalidParams,
                           QStringLiteral("No finger is down: an empty frame has nothing to lift"),
                           QJsonObject{{QStringLiteral("method"), methodName}});
  }
  if (TouchSimulator::isHeld() && TouchSimulator::heldWindow() != surface.window) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Fingers are down on another window: lift them first with points []"),
        QJsonObject{{QStringLiteral("method"), methodName},
                    {QStringLiteral("heldWindowObjectId"),
                     ObjectRegistry::instance()->objectId(TouchSimulator::heldWindow())}});
  }

  const QList<TouchReport> reports =
      dryRun ? TouchSimulator::plan(fingers) : TouchSimulator::frame(surface.window, fingers);
  QJsonObject result{
      {QStringLiteral("ok"), true},
      {QStringLiteral("deferred"), !dryRun},
      {QStringLiteral("dryRun"), dryRun},
      {QStringLiteral("windowObjectId"), ObjectRegistry::instance()->objectId(surface.window)},
      {QStringLiteral("touches"), serializeTouchReports(reports)}};
  if (surface.view) {
    result[QStringLiteral("viewObjectId")] = ObjectRegistry::instance()->objectId(surface.view);
  }
  return result;
}
#endif  // QTPILOT_HAS_TOUCH

QJsonObject handleUiWheel(const QJsonObject& params) {
  const QString kMethod = QStringLiteral("qt.ui.wheel");
  QObject* obj = resolveObjectParam(params, kMethod);
  const QString objectId = params[QStringLiteral("objectId")].toString();
  const Qt::KeyboardModifiers modifiers =
      ModifierParser::parse(params.value(QStringLiteral("modifiers")), kMethod);

  const QString device = params[QStringLiteral("device")].toString(QStringLiteral("mouse"));
  if (device != QStringLiteral("mouse") && device != QStringLiteral("trackpad")) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Parameter 'device' must be 'mouse' or 'trackpad'"),
        QJsonObject{{QStringLiteral("method"), kMethod}, {QStringLiteral("device"), device}});
  }
  const QString route = params[QStringLiteral("route")].toString(QStringLiteral("window"));
  if (route != QStringLiteral("window") && route != QStringLiteral("direct")) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Parameter 'route' must be 'window' or 'direct'"),
        QJsonObject{{QStringLiteral("method"), kMethod}, {QStringLiteral("route"), route}});
  }
  const QJsonValue rawNotches = params.value(QStringLiteral("notches"));
  if (!rawNotches.isUndefined() && !rawNotches.isDouble()) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Parameter 'notches' must be a non-zero integer"),
        QJsonObject{{QStringLiteral("method"), kMethod}, {QStringLiteral("notches"), rawNotches}});
  }
  const int notches = rawNotches.isUndefined() ? 1 : rawNotches.toInt();
  if (notches == 0 || qAbs(notches) > 100) {
    throw JsonRpcException(
        JsonRpcError::kInvalidParams,
        QStringLiteral("Parameter 'notches' must be between -100 and 100, not 0"),
        QJsonObject{{QStringLiteral("method"), kMethod}, {QStringLiteral("notches"), notches}});
  }

  // One notch of a standard mouse wheel is 120 eighths of a degree, positive
  // away from the user. A trackpad reports pixels as well; callers can override
  // either delta per event.
  const int sign = notches > 0 ? 1 : -1;
  QPoint angleDelta = optionalDelta(params, QStringLiteral("angleDelta"), kMethod);
  if (angleDelta.isNull()) {
    angleDelta = QPoint(0, 120 * sign);
  }
  QPoint pixelDelta = optionalDelta(params, QStringLiteral("pixelDelta"), kMethod);
  if (pixelDelta.isNull() && device == QStringLiteral("trackpad")) {
    pixelDelta = QPoint(0, 20 * sign);
  }

  QWidget* target = nullptr;
  QPointF point;
  QString kind;
  if (auto* item = qobject_cast<QGraphicsObject*>(obj)) {
    QGraphicsView* requestedView =
        resolveViewParam(params, QStringLiteral("viewObjectId"), kMethod);
    QGraphicsView* view = resolveGraphicsItemView(item, requestedView, kMethod);
    const ItemTargeting::Target itemTarget = ItemTargeting::resolve(item, view, params, kMethod);
    target = view->viewport();
    point = QPointF(itemTarget.viewportPoint);
    // A position the caller gave is kept exact rather than rounded to the pixel the
    // targeting validated: it is where a high-resolution pointer would be.
    const QJsonValue rawPosition = params.value(QStringLiteral("position"));
    if (rawPosition.isObject()) {
      const QJsonObject position = rawPosition.toObject();
      point = view->viewportTransform().map(
          item->mapToScene(QPointF(requireCoordinate(position, QStringLiteral("x"), kMethod),
                                   requireCoordinate(position, QStringLiteral("y"), kMethod))));
    }
    kind = QStringLiteral("graphicsItem");
  } else if (auto* widget = qobject_cast<QWidget*>(obj)) {
    // A scroll area is addressed by its object, but input reaches its viewport, so a
    // position is in viewport coordinates: the space item geometry and this reply use.
    auto* area = qobject_cast<QAbstractScrollArea*>(widget);
    target = area ? area->viewport() : widget;
    const QJsonValue rawPosition = params.value(QStringLiteral("position"));
    if (!rawPosition.isUndefined() && !rawPosition.isNull()) {
      if (!rawPosition.isObject()) {
        throw JsonRpcException(
            JsonRpcError::kInvalidParams,
            QStringLiteral("Parameter 'position' must be an object with numeric x/y fields"),
            QJsonObject{{QStringLiteral("method"), kMethod},
                        {QStringLiteral("position"), rawPosition}});
      }
      const QJsonObject position = rawPosition.toObject();
      point = QPointF(requireCoordinate(position, QStringLiteral("x"), kMethod),
                      requireCoordinate(position, QStringLiteral("y"), kMethod));
    } else {
      point = QPointF(target->rect().center());
    }
    kind = QStringLiteral("widget");
  } else {
    throw JsonRpcException(
        ErrorCode::kObjectNotWidget,
        QStringLiteral("Object is neither a widget nor a graphics item: %1").arg(objectId),
        QJsonObject{
            {QStringLiteral("objectId"), objectId},
            {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}});
  }

  if (!QRectF(target->rect()).contains(point)) {
    throw JsonRpcException(ErrorCode::kCoordinateOutOfBounds,
                           QStringLiteral("Wheel point is outside the target widget"),
                           QJsonObject{{QStringLiteral("method"), kMethod},
                                       {QStringLiteral("objectId"), objectId},
                                       {QStringLiteral("x"), point.x()},
                                       {QStringLiteral("y"), point.y()}});
  }

  RoutedPoint routed =
      route == QStringLiteral("window")
          ? routeThroughProxies(target, point)
          : RoutedPoint{target, point, QJsonArray{ObjectRegistry::instance()->objectId(target)}};
  // Where the pointer would have to be must be somewhere a user can put it: inside the
  // outermost viewport, not scrolled or zoomed out of its view.
  if (!QRectF(routed.widget->rect()).contains(routed.point)) {
    throw JsonRpcException(ErrorCode::kCoordinateOutOfBounds,
                           QStringLiteral("Wheel point is not visible in the outermost view"),
                           QJsonObject{{QStringLiteral("method"), kMethod},
                                       {QStringLiteral("objectId"), objectId},
                                       {QStringLiteral("chain"), routed.chain},
                                       {QStringLiteral("x"), routed.point.x()},
                                       {QStringLiteral("y"), routed.point.y()}});
  }
  if (!routed.reachable) {
    throw JsonRpcException(
        ErrorCode::kCoordinateOutOfBounds,
        QStringLiteral("Wheel point is clipped or covered where the target is embedded"),
        QJsonObject{{QStringLiteral("method"), kMethod},
                    {QStringLiteral("objectId"), objectId},
                    {QStringLiteral("chain"), routed.chain},
                    {QStringLiteral("x"), routed.point.x()},
                    {QStringLiteral("y"), routed.point.y()}});
  }
  const QPointF globalPoint = mapToGlobalUnrounded(routed.widget, routed.point);
  // A dry run answers "could a user put the pointer here, and where does it land?"
  // without turning the wheel.
  const bool dryRun = params.value(QStringLiteral("dryRun")).toBool(false);

  // Queued, like clicks: the application's wheel handler may run arbitrary code
  // (a zoom can relayout and repaint a whole scene), and must not run inside
  // this request's dispatch.
  const bool trackpad = device == QStringLiteral("trackpad");
  const int count = qAbs(notches);
  QPointer<QWidget> safeWidget(routed.widget);
  const QPointF localPoint = routed.point;
  if (!dryRun) {
    QMetaObject::invokeMethod(
        routed.widget,
        [safeWidget, localPoint, globalPoint, angleDelta, pixelDelta, modifiers, trackpad,
         count]() {
          auto deliver = [&](Qt::ScrollPhase phase, QPoint pixels, QPoint angle) {
            if (!safeWidget) {
              return;
            }
            QWheelEvent event(
                localPoint, globalPoint, pixels, angle, Qt::NoButton, modifiers, phase, false,
                trackpad ? Qt::MouseEventSynthesizedBySystem : Qt::MouseEventNotSynthesized);
            QCoreApplication::sendEvent(safeWidget, &event);
          };
          if (trackpad) {
            deliver(Qt::ScrollBegin, QPoint(), QPoint());
            for (int i = 0; i < count; ++i) {
              deliver(Qt::ScrollUpdate, pixelDelta, angleDelta);
            }
            deliver(Qt::ScrollEnd, QPoint(), QPoint());
          } else {
            for (int i = 0; i < count; ++i) {
              deliver(Qt::NoScrollPhase, pixelDelta, angleDelta);
            }
          }
        },
        Qt::QueuedConnection);
  }

  return QJsonObject{
      {QStringLiteral("ok"), true},
      {QStringLiteral("deferred"), !dryRun},
      {QStringLiteral("dryRun"), dryRun},
      {QStringLiteral("target"), kind},
      {QStringLiteral("device"), device},
      {QStringLiteral("route"), route},
      {QStringLiteral("deliveredTo"), ObjectRegistry::instance()->objectId(routed.widget)},
      {QStringLiteral("chain"), routed.chain},
      {QStringLiteral("position"), QJsonObject{{QStringLiteral("x"), routed.point.x()},
                                               {QStringLiteral("y"), routed.point.y()}}},
      {QStringLiteral("globalPosition"),
       QJsonObject{{QStringLiteral("x"), globalPoint.x()}, {QStringLiteral("y"), globalPoint.y()}}},
      {QStringLiteral("events"), dryRun ? 0 : (trackpad ? count + 2 : count)}};
}

}  // anonymous namespace

// ============================================================================
// Constructor - register all method groups
// ============================================================================

NativeModeApi::NativeModeApi(JsonRpcHandler* handler, QObject* parent)
    : QObject(parent), m_handler(handler) {
  registerSystemMethods();
  registerObjectMethods();
  registerPropertyMethods();
  registerMethodMethods();
  registerSignalMethods();
  registerEventMethods();
  registerUiMethods();
  registerNameMapMethods();
  registerQmlMethods();
  registerModelMethods();
}

// ============================================================================
// System methods: qt.ping, qt.version
// ============================================================================

void NativeModeApi::registerSystemMethods() {
  // qt.ping - liveness check
  m_handler->RegisterMethod(QStringLiteral("qt.ping"), [](const QString& /*params*/) -> QString {
    qint64 now = QDateTime::currentMSecsSinceEpoch();

    QJsonObject result;
    result[QStringLiteral("pong")] = true;
    result[QStringLiteral("timestamp")] = now;
    result[QStringLiteral("eventLoopLatency")] = 0;
    // Identify the process, so a client can tell it reached the wrong app.
    result[QStringLiteral("pid")] = QCoreApplication::applicationPid();
    result[QStringLiteral("appName")] = QCoreApplication::applicationName();
    result[QStringLiteral("appVersion")] = QCoreApplication::applicationVersion();
    result[QStringLiteral("executable")] = QCoreApplication::applicationFilePath();
    result[QStringLiteral("qtVersion")] = QString::fromLatin1(qVersion());

    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // qt.version - version info with deprecation notice
  m_handler->RegisterMethod(QStringLiteral("qt.version"), [](const QString& /*params*/) -> QString {
    QJsonArray deprecated;
    deprecated.append(QStringLiteral("qtpilot.*"));

    QJsonObject result;
    result[QStringLiteral("version")] = QString::fromUtf8(kVersion);
    result[QStringLiteral("protocolVersion")] = kProtocolVersion;
    result[QStringLiteral("protocol")] = QStringLiteral("jsonrpc-2.0");
    result[QStringLiteral("name")] = QStringLiteral("qtPilot");
    result[QStringLiteral("mode")] = QStringLiteral("native");
    result[QStringLiteral("deprecated")] = deprecated;

    return envelopeToString(ResponseEnvelope::wrap(result));
  });

  // qt.sync - flush pending events and synchronize with main loop
  m_handler->RegisterMethod(QStringLiteral("qt.sync"), [](const QString& /*params*/) -> QString {
    const qint64 startMs = QDateTime::currentMSecsSinceEpoch();

    // 1. Process all pending posted events in the Qt main event loop.
    // Because Qt's event loop is strictly FIFO, all earlier queued click/key events
    // and their immediately triggered signal emissions run to completion here.
    QCoreApplication::processEvents(QEventLoop::AllEvents);

    // 2. Flush any deferred deletions resulting from widget teardown.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

    const qint64 finishMs = QDateTime::currentMSecsSinceEpoch();

    QJsonObject result;
    result[QStringLiteral("synced")] = true;
    result[QStringLiteral("timestamp")] = finishMs;
    result[QStringLiteral("elapsedMs")] = finishMs - startMs;

    // Report active modal or popup widgets if opened by the processed events
    if (auto* modal = QApplication::activeModalWidget()) {
      result[QStringLiteral("activeModal")] = ObjectRegistry::instance()->objectId(modal);
    }
    if (auto* popup = QApplication::activePopupWidget()) {
      result[QStringLiteral("activePopup")] = ObjectRegistry::instance()->objectId(popup);
    }

    return envelopeToString(ResponseEnvelope::wrap(result));
  });
}

// ============================================================================
// Object discovery: qt.objects.*
// ============================================================================

void NativeModeApi::registerObjectMethods() {
  // qt.objects.tree - object tree
  m_handler->RegisterMethod(
      QStringLiteral("qt.objects.tree"), [](const QString& params) -> QString {
        auto p = parseParams(params);

        QObject* rootObj = nullptr;
        QString rootId = p[QStringLiteral("root")].toString();
        if (!rootId.isEmpty()) {
          auto rootRes = ObjectResolver::resolveExpected(rootId);
          if (!rootRes) {
            throw JsonRpcException(
                ErrorCode::kObjectNotFound, QStringLiteral("Root object not found: %1").arg(rootId),
                QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.objects.tree")},
                            {QStringLiteral("root"), rootId}});
          }
          rootObj = *rootRes;
        }

        int maxDepth = p[QStringLiteral("maxDepth")].toInt(-1);

        QJsonObject tree = serializeObjectTree(rootObj, maxDepth);
        return envelopeToString(ResponseEnvelope::wrap(tree));
      });

  // qt.objects.inspect - consolidated read-only introspection with parts selector
  m_handler->RegisterMethod(
      QStringLiteral("qt.objects.inspect"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QObject* obj = resolveObjectParam(p, QStringLiteral("qt.objects.inspect"));
        QString objectId = p[QStringLiteral("objectId")].toString();

        static const QStringList allParts = {
            QStringLiteral("info"),    QStringLiteral("properties"), QStringLiteral("methods"),
            QStringLiteral("signals"), QStringLiteral("qml"),        QStringLiteral("geometry"),
            QStringLiteral("model")};

        QStringList requestedParts;
        QJsonValue partsValue = p[QStringLiteral("parts")];
        if (partsValue.isUndefined() || partsValue.isNull()) {
          requestedParts << QStringLiteral("info");
        } else if (partsValue.isString()) {
          QString s = partsValue.toString();
          if (s == QStringLiteral("all")) {
            requestedParts = allParts;
          } else {
            requestedParts << s;
          }
        } else if (partsValue.isArray()) {
          for (const auto& v : partsValue.toArray()) {
            if (!v.isString()) {
              throw JsonRpcException(
                  JsonRpcError::kInvalidParams,
                  QStringLiteral("Parameter 'parts' array elements must be strings"),
                  QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.objects.inspect")}});
            }
            requestedParts << v.toString();
          }
        } else {
          throw JsonRpcException(
              JsonRpcError::kInvalidParams,
              QStringLiteral("Parameter 'parts' must be a string or an array of strings"),
              QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.objects.inspect")}});
        }

        for (const QString& part : requestedParts) {
          if (!allParts.contains(part)) {
            QJsonArray validArray;
            for (const QString& v : allParts)
              validArray.append(v);
            validArray.append(QStringLiteral("all"));
            throw JsonRpcException(ErrorCode::kInvalidField,
                                   QStringLiteral("Unknown part: %1").arg(part),
                                   QJsonObject{{QStringLiteral("field"), part},
                                               {QStringLiteral("validFields"), validArray}});
          }
        }

        QJsonObject result;

        if (requestedParts.contains(QStringLiteral("info"))) {
          result[QStringLiteral("info")] = MetaInspector::objectInfo(obj);
        }
        if (requestedParts.contains(QStringLiteral("properties"))) {
          bool declaredOnly = p[QStringLiteral("declaredOnly")].toBool(false);
          QString propertyName = p[QStringLiteral("propertyName")].toString();
          result[QStringLiteral("properties")] =
              MetaInspector::listProperties(obj, declaredOnly, propertyName);
        }
        if (requestedParts.contains(QStringLiteral("methods"))) {
          result[QStringLiteral("methods")] = MetaInspector::listMethods(obj);
        }
        if (requestedParts.contains(QStringLiteral("signals"))) {
          result[QStringLiteral("signals")] = MetaInspector::listSignals(obj);
        }
        if (requestedParts.contains(QStringLiteral("qml"))) {
          QmlItemInfo qmlInfo = inspectQmlItem(obj);
          if (qmlInfo.isQmlItem) {
            QJsonObject qmlResult;
            qmlResult[QStringLiteral("isQmlItem")] = true;
            qmlResult[QStringLiteral("qmlId")] = qmlInfo.qmlId;
            qmlResult[QStringLiteral("qmlFile")] = qmlInfo.qmlFile;
            qmlResult[QStringLiteral("qmlTypeName")] = qmlInfo.shortTypeName;
            result[QStringLiteral("qml")] = qmlResult;
          } else {
            result[QStringLiteral("qml")] = QJsonValue();
          }
        }
        if (requestedParts.contains(QStringLiteral("geometry"))) {
          if (auto* item = qobject_cast<QGraphicsObject*>(obj)) {
            // Scene coordinates, matching what "pos" already reports. Doubles,
            // not ints: graphics coordinates are qreal.
            //
            // Taken from HitTest::graphicsItemGeometry rather than recomputed,
            // so the boundingRect()-not-childrenBoundingRect() decision lives
            // in exactly one place. The shape here stays flat to match the
            // widget branch below.
            const QJsonObject sceneRect =
                HitTest::graphicsItemGeometry(item)[QStringLiteral("scene")].toObject();
            QJsonObject geom;
            geom[QStringLiteral("x")] = sceneRect.value(QStringLiteral("x"));
            geom[QStringLiteral("y")] = sceneRect.value(QStringLiteral("y"));
            geom[QStringLiteral("width")] = sceneRect.value(QStringLiteral("width"));
            geom[QStringLiteral("height")] = sceneRect.value(QStringLiteral("height"));
            geom[QStringLiteral("visible")] = item->isVisible();
            geom[QStringLiteral("coordinateSpace")] = QStringLiteral("scene");
            result[QStringLiteral("geometry")] = geom;
          } else if (auto* widget = qobject_cast<QWidget*>(obj)) {
            QJsonObject geom;
            geom[QStringLiteral("x")] = widget->x();
            geom[QStringLiteral("y")] = widget->y();
            geom[QStringLiteral("width")] = widget->width();
            geom[QStringLiteral("height")] = widget->height();
            geom[QStringLiteral("visible")] = widget->isVisible();
            // Emitted on both branches so it is a discriminator a client can
            // switch on, rather than a presence test that cannot tell a widget
            // from an older probe build.
            geom[QStringLiteral("coordinateSpace")] = QStringLiteral("parent");
            result[QStringLiteral("geometry")] = geom;
          } else {
            result[QStringLiteral("geometry")] = QJsonValue();
          }
        }
        if (requestedParts.contains(QStringLiteral("model"))) {
          QAbstractItemModel* model = ModelNavigator::resolveModel(obj);
          if (model) {
            QJsonObject modelInfo;
            modelInfo[QStringLiteral("rowCount")] = model->rowCount();
            modelInfo[QStringLiteral("columnCount")] = model->columnCount();
            QJsonObject roleNames;
            const auto roles = model->roleNames();
            for (auto it = roles.constBegin(); it != roles.constEnd(); ++it) {
              roleNames[QString::number(it.key())] = QString::fromUtf8(it.value());
            }
            modelInfo[QStringLiteral("roleNames")] = roleNames;
            modelInfo[QStringLiteral("hasChildren")] = model->hasChildren();
            result[QStringLiteral("model")] = modelInfo;
          } else {
            result[QStringLiteral("model")] = QJsonValue();
          }
        }

        return envelopeToString(ResponseEnvelope::wrap(result, objectId));
      });

  // qt.objects.search - unified discovery: objectName / className / properties filters
  m_handler->RegisterMethod(
      QStringLiteral("qt.objects.search"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString objectName = p[QStringLiteral("objectName")].toString();
        if (objectName.isEmpty()) {
          objectName = p[QStringLiteral("name")].toString();
        }
        QString className = p[QStringLiteral("className")].toString();
        if (className.isEmpty()) {
          className = p[QStringLiteral("class_name")].toString();
        }
        // A glob over the whole objectName ("dvTabletRail_*", "*Toggle"): agents rarely know a
        // delegate's exact name, and listing a whole class to filter it client-side is slow.
        QString namePattern = p[QStringLiteral("objectNamePattern")].toString();
        if (namePattern.isEmpty()) {
          namePattern = p[QStringLiteral("name_pattern")].toString();
        }
        if (!namePattern.isEmpty() && !objectName.isEmpty()) {
          throw JsonRpcException(
              JsonRpcError::kInvalidParams,
              QStringLiteral("Pass objectName or objectNamePattern, not both"),
              QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.objects.search")}});
        }
        GlobPattern nameGlob;
        if (!namePattern.isEmpty()) {
          const std::optional<GlobPattern> parsed = GlobPattern::parse(namePattern);
          if (!parsed) {
            throw JsonRpcException(
                JsonRpcError::kInvalidParams,
                QStringLiteral("Invalid objectNamePattern: %1").arg(namePattern),
                QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.objects.search")},
                            {QStringLiteral("objectNamePattern"), namePattern}});
          }
          nameGlob = *parsed;
        }
        QJsonObject propFilters = p[QStringLiteral("properties")].toObject();
        QString rootId = p[QStringLiteral("root")].toString();
        if (rootId.isEmpty()) {
          rootId = p[QStringLiteral("rootId")].toString();
        }
        if (rootId.isEmpty()) {
          rootId = p[QStringLiteral("root_id")].toString();
        }
        int limit = p.contains(QStringLiteral("limit")) ? p[QStringLiteral("limit")].toInt() : 50;

        if (limit < 0) {
          throw JsonRpcException(
              JsonRpcError::kInvalidParams, QStringLiteral("limit must be >= 0"),
              QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.objects.search")}});
        }

        QObject* rootObj = nullptr;
        if (!rootId.isEmpty()) {
          auto rootRes = ObjectResolver::resolveExpected(rootId);
          if (!rootRes) {
            throw JsonRpcException(
                ErrorCode::kObjectNotFound, QStringLiteral("Root object not found: %1").arg(rootId),
                QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.objects.search")},
                            {QStringLiteral("root"), rootId}});
          }
          rootObj = *rootRes;
          if (rootObj->thread() != QThread::currentThread()) {
            throw JsonRpcException(
                JsonRpcError::kInvalidParams,
                QStringLiteral("Root object lives on another thread and cannot be searched: %1")
                    .arg(rootId),
                QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.objects.search")},
                            {QStringLiteral("root"), rootId}});
          }
        }

        // Only objects this thread owns are looked at (see collectOwned()). Each
        // candidate is then watched through a QPointer: property filters and ID
        // generation run application getters, which may destroy it -- or any
        // candidate after it. Those are skipped and counted, never dereferenced.
        // No registry lock is held here, so a getter that waits on a thread that
        // creates objects cannot deadlock against the creation hook.
        auto* registry = ObjectRegistry::instance();
        const OwnedObjects candidates =
            registry->collectOwned(ObjectFilter{className, objectName, nameGlob}, rootObj);

        enum class Skip { Destroyed, Mismatch };
        using Candidate = QPointer<QObject>;

        auto alive = [](const Candidate& weak) -> qtPilot::expected<QObject*, Skip> {
          if (weak.isNull()) {
            return qtPilot::unexpected(Skip::Destroyed);
          }
          return weak.data();
        };

        auto matchProperties = [&](const Candidate& weak) -> qtPilot::expected<QObject*, Skip> {
          for (auto it = propFilters.constBegin(); it != propFilters.constEnd(); ++it) {
            auto propRes = MetaInspector::getPropertyExpected(weak.data(), it.key());
            if (weak.isNull()) {
              return qtPilot::unexpected(Skip::Destroyed);
            }
            if (!propRes.has_value() || *propRes != it.value()) {
              return qtPilot::unexpected(Skip::Mismatch);
            }
          }
          return weak.data();
        };

        auto describeMatch = [&](const Candidate& weak) -> qtPilot::expected<QJsonObject, Skip> {
          // objectId() reads the `text` property of unnamed objects -- this one and
          // its siblings -- and comes back empty if a getter destroyed anything.
          // Once whatever died is gone, a second attempt usually succeeds.
          QString objId;
          for (int attempt = 0; attempt < 3 && objId.isEmpty() && !weak.isNull(); ++attempt) {
            objId = registry->objectId(weak.data());
          }
          if (objId.isEmpty()) {
            return qtPilot::unexpected(Skip::Destroyed);
          }
          return alive(weak).transform([&](QObject* obj) {
            QJsonObject entry;
            entry[QStringLiteral("objectId")] = objId;
            entry[QStringLiteral("className")] = QString::fromUtf8(obj->metaObject()->className());
            entry[QStringLiteral("objectName")] = obj->objectName();
            entry[QStringLiteral("numericId")] = ObjectResolver::assignNumericId(obj);
            return entry;
          });
        };

        QJsonArray matches;
        bool truncated = false;
        int skippedDestroyed = 0;
        for (const Candidate& weak : candidates.objects) {
          const auto matched =
              alive(weak).and_then([&](QObject*) { return matchProperties(weak); });
          // Only a real match beyond the limit makes the result truncated.
          if (matched && matches.size() >= limit) {
            truncated = true;
            break;
          }
          const auto outcome = matched.and_then([&](QObject*) { return describeMatch(weak); });
          if (outcome) {
            matches.append(*outcome);
          } else if (outcome.error() == Skip::Destroyed) {
            ++skippedDestroyed;
          }
        }

        QJsonObject result;
        result[QStringLiteral("objects")] = matches;
        result[QStringLiteral("count")] = matches.size();
        result[QStringLiteral("truncated")] = truncated;
        if (skippedDestroyed > 0) {
          result[QStringLiteral("skippedDestroyed")] = skippedDestroyed;
        }
        if (candidates.skippedForeignThread > 0) {
          result[QStringLiteral("skippedForeignThread")] = candidates.skippedForeignThread;
        }
        return envelopeToString(ResponseEnvelope::wrap(result));
      });
}

// ============================================================================
// Properties: qt.properties.*
// ============================================================================

void NativeModeApi::registerPropertyMethods() {
  // qt.properties.get
  m_handler->RegisterMethod(
      QStringLiteral("qt.properties.get"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString objectId = p[QStringLiteral("objectId")].toString();

        auto res = tryResolveObjectParam(p, QStringLiteral("qt.properties.get"))
                       .and_then([&](QObject* obj) {
                         return requireStringParam(p, QStringLiteral("name"),
                                                   QStringLiteral("qt.properties.get"))
                             .and_then([&](const QString& name) {
                               return MetaInspector::getPropertyExpected(obj, name).transform_error(
                                   [&](const PropertyError& err) {
                                     return JsonRpcException(
                                         ErrorCode::kPropertyNotFound, err.message,
                                         QJsonObject{{QStringLiteral("objectId"), objectId},
                                                     {QStringLiteral("property"), name}});
                                   });
                             });
                       })
                       .transform([&](const QJsonValue& value) {
                         QJsonObject result;
                         result[QStringLiteral("value")] = value;
                         return envelopeToString(ResponseEnvelope::wrap(result, objectId));
                       });

        if (!res) {
          throw res.error();
        }
        return *res;
      });

  // qt.properties.set
  m_handler->RegisterMethod(
      QStringLiteral("qt.properties.set"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString objectId = p[QStringLiteral("objectId")].toString();

        auto res = tryResolveObjectParam(p, QStringLiteral("qt.properties.set"))
                       .and_then([&](QObject* obj) {
                         return requireStringParam(p, QStringLiteral("name"),
                                                   QStringLiteral("qt.properties.set"))
                             .and_then([&](const QString& name) {
                               return requireValueParam(p, QStringLiteral("value"),
                                                        QStringLiteral("qt.properties.set"))
                                   .and_then([&](const QJsonValue& value) {
                                     return MetaInspector::setPropertyExpected(obj, name, value)
                                         .transform_error([&](const PropertyError& err) {
                                           int code = (err.kind == PropertyErrorKind::ReadOnly)
                                                          ? ErrorCode::kPropertyReadOnly
                                                          : ErrorCode::kPropertyTypeMismatch;
                                           return JsonRpcException(
                                               code, err.message,
                                               QJsonObject{{QStringLiteral("objectId"), objectId},
                                                           {QStringLiteral("property"), name}});
                                         });
                                   });
                             });
                       })
                       .transform([&]() {
                         QJsonObject result;
                         result[QStringLiteral("ok")] = true;
                         return envelopeToString(ResponseEnvelope::wrap(result, objectId));
                       });

        if (!res) {
          throw res.error();
        }
        return *res;
      });
}

// ============================================================================
// Methods: qt.methods.*
// ============================================================================

void NativeModeApi::registerMethodMethods() {
  // qt.methods.invoke
  m_handler->RegisterMethod(
      QStringLiteral("qt.methods.invoke"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString objectId = p[QStringLiteral("objectId")].toString();

        const bool deferred =
            optionalBool(p, QStringLiteral("deferred"), false, QStringLiteral("qt.methods.invoke"));

        auto toRpcError = [&](const QString& method) {
          return [&objectId, method](const MethodError& err) {
            int code = (err.kind == MethodErrorKind::NotFound) ? ErrorCode::kMethodNotFound
                                                               : ErrorCode::kMethodInvocationFailed;
            return JsonRpcException(code, err.message,
                                    QJsonObject{{QStringLiteral("objectId"), objectId},
                                                {QStringLiteral("method"), method}});
          };
        };

        // Preparation happens now in both modes, so a bad method or argument is
        // reported to this caller. Only the call itself is deferred.
        auto run =
            [&](QObject* obj, const QString& method,
                PreparedInvocation prepared) -> qtPilot::expected<QJsonObject, JsonRpcException> {
          if (deferred) {
            // Queued to the target's thread: for another thread's object, one whose
            // event loop may never run it, after the caller was told it was queued.
            if (obj->thread() != QThread::currentThread()) {
              return qtPilot::unexpected(JsonRpcException(
                  JsonRpcError::kInvalidParams,
                  QStringLiteral("Cannot defer a call on an object another thread owns: %1")
                      .arg(objectId),
                  QJsonObject{{QStringLiteral("objectId"), objectId},
                              {QStringLiteral("method"), method}}));
            }
            queueInvocation(obj, std::move(prepared));
            return QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("deferred"), true}};
          }
          return prepared.invoke(obj)
              .transform([](const QJsonValue& value) {
                return QJsonObject{{QStringLiteral("result"), value}};
              })
              .transform_error(toRpcError(method));
        };

        auto res = tryResolveObjectParam(p, QStringLiteral("qt.methods.invoke"))
                       .and_then([&](QObject* obj) {
                         return requireStringParam(p, QStringLiteral("method"),
                                                   QStringLiteral("qt.methods.invoke"))
                             .and_then([&](const QString& method) {
                               return MetaInspector::prepareInvocation(
                                          obj, method, p[QStringLiteral("args")].toArray())
                                   .transform_error(toRpcError(method))
                                   .and_then([&](PreparedInvocation prepared) {
                                     return run(obj, method, std::move(prepared));
                                   });
                             });
                       })
                       .transform([&](const QJsonObject& resultObj) {
                         return envelopeToString(ResponseEnvelope::wrap(resultObj, objectId));
                       });

        if (!res) {
          throw res.error();
        }
        return *res;
      });
}

// ============================================================================
// Signals: qt.signals.*
// ============================================================================

void NativeModeApi::registerSignalMethods() {
  // qt.signals.subscribe
  m_handler->RegisterMethod(
      QStringLiteral("qt.signals.subscribe"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString objectId = p[QStringLiteral("objectId")].toString();
        QString signal = p[QStringLiteral("signal")].toString();
        const auto exclusiveValue = p.value(QStringLiteral("exclusive"));
        if (!exclusiveValue.isUndefined() && !exclusiveValue.isBool()) {
          throw JsonRpcException(JsonRpcError::kInvalidParams,
                                 QStringLiteral("exclusive must be a boolean"));
        }
        const bool exclusive = exclusiveValue.toBool(false);

        if (objectId.isEmpty() || signal.isEmpty()) {
          throw JsonRpcException(
              JsonRpcError::kInvalidParams,
              QStringLiteral("Missing required parameters: objectId, signal"),
              QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.signals.subscribe")}});
        }

        auto res = SignalMonitor::instance()
                       ->subscribeExpected(objectId, signal, exclusive)
                       .transform_error([&](const SignalError& err) {
                         int code = (err.kind == SignalErrorKind::ObjectNotFound)
                                        ? ErrorCode::kObjectNotFound
                                        : ErrorCode::kSignalNotFound;
                         if (err.kind == SignalErrorKind::CapacityExceeded) {
                           code = JsonRpcError::kServerError;
                         }
                         return JsonRpcException(code, err.message,
                                                 QJsonObject{{QStringLiteral("objectId"), objectId},
                                                             {QStringLiteral("signal"), signal}});
                       })
                       .transform([&](const QString& subId) {
                         QJsonObject result;
                         result[QStringLiteral("subscriptionId")] = subId;
                         result[QStringLiteral("exclusive")] = exclusive;
                         return envelopeToString(ResponseEnvelope::wrap(result, objectId));
                       });

        if (!res) {
          throw res.error();
        }
        return *res;
      });

  // qt.signals.unsubscribe
  m_handler->RegisterMethod(
      QStringLiteral("qt.signals.unsubscribe"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString subscriptionId = p[QStringLiteral("subscriptionId")].toString();

        if (subscriptionId.isEmpty()) {
          throw JsonRpcException(
              JsonRpcError::kInvalidParams,
              QStringLiteral("Missing required parameter: subscriptionId"),
              QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.signals.unsubscribe")}});
        }

        SignalMonitor::instance()->unsubscribe(subscriptionId);
        QJsonObject result;
        result[QStringLiteral("ok")] = true;
        return envelopeToString(ResponseEnvelope::wrap(result));
      });

  // qt.signals.setLifecycle
  m_handler->RegisterMethod(QStringLiteral("qt.signals.setLifecycle"),
                            [](const QString& params) -> QString {
                              auto p = parseParams(params);
                              bool enabled = p[QStringLiteral("enabled")].toBool();

                              SignalMonitor::instance()->setLifecycleNotificationsEnabled(enabled);
                              QJsonObject result;
                              result[QStringLiteral("enabled")] = enabled;
                              return envelopeToString(ResponseEnvelope::wrap(result));
                            });
}

// ============================================================================
// Event capture: qt.events.*
// ============================================================================

void NativeModeApi::registerEventMethods() {
  // qt.events.start - start global event capture
  m_handler->RegisterMethod(QStringLiteral("qt.events.start"),
                            [](const QString& /*params*/) -> QString {
                              EventCapture::instance()->startCapture();
                              QJsonObject result;
                              result[QStringLiteral("capturing")] = true;
                              return envelopeToString(ResponseEnvelope::wrap(result));
                            });

  // qt.events.stop - stop global event capture
  m_handler->RegisterMethod(QStringLiteral("qt.events.stop"),
                            [](const QString& /*params*/) -> QString {
                              EventCapture::instance()->stopCapture();
                              QJsonObject result;
                              result[QStringLiteral("capturing")] = false;
                              return envelopeToString(ResponseEnvelope::wrap(result));
                            });
}

// ============================================================================
// UI interaction: qt.ui.*
// ============================================================================

void NativeModeApi::registerUiMethods() {
  // qt.ui.click
  m_handler->RegisterMethod(QStringLiteral("qt.ui.click"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    QString objectId = p[QStringLiteral("objectId")].toString();

    // Defer the actual click. This handler runs inside the WebSocket message dispatch
    // (QWebSocketPrivate::processData). Clicking synchronously runs the target's slot
    // inline — and if that slot spins a nested/modal event loop (e.g. a button that opens
    // a modal dialog, or a Save that shows a modal progress dialog), the nested loop
    // re-enters WebSocket frame processing. QtWebSockets is not reentrant, so processData
    // dereferences a half-updated state and SIGSEGVs. Queuing the click makes it run from
    // the top of the event loop after processData has fully unwound. QPointer guards
    // against the widget being destroyed before the queued call fires. Graphics
    // items use the same queued path, targeted at the rendering view's viewport.
    QJsonObject result = handleUiClickLike(p, QStringLiteral("qt.ui.click"), false);
    return envelopeToString(ResponseEnvelope::wrap(result, objectId));
  });

  // qt.ui.doubleClick
  m_handler->RegisterMethod(
      QStringLiteral("qt.ui.doubleClick"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString objectId = p[QStringLiteral("objectId")].toString();
        QJsonObject result = handleUiClickLike(p, QStringLiteral("qt.ui.doubleClick"), true);
        return envelopeToString(ResponseEnvelope::wrap(result, objectId));
      });

  // qt.ui.contextMenu
  m_handler->RegisterMethod(QStringLiteral("qt.ui.contextMenu"),
                            [](const QString& params) -> QString {
                              auto p = parseParams(params);
                              QString objectId = p[QStringLiteral("objectId")].toString();
                              QJsonObject result = handleUiContextMenu(p);
                              return envelopeToString(ResponseEnvelope::wrap(result, objectId));
                            });

  // qt.ui.activeMenu
  m_handler->RegisterMethod(QStringLiteral("qt.ui.activeMenu"),
                            [](const QString& /*params*/) -> QString {
                              QJsonObject result = handleUiActiveMenu();
                              return envelopeToString(ResponseEnvelope::wrap(result));
                            });

  // qt.ui.activateMenuItem
  m_handler->RegisterMethod(QStringLiteral("qt.ui.activateMenuItem"),
                            [](const QString& params) -> QString {
                              auto p = parseParams(params);
                              QJsonObject result = handleUiActivateMenuItem(p);
                              return envelopeToString(ResponseEnvelope::wrap(result));
                            });

  // qt.ui.sendKeys
  m_handler->RegisterMethod(QStringLiteral("qt.ui.sendKeys"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    QString objectId = p[QStringLiteral("objectId")].toString();

    QJsonObject result = handleUiSendKeys(p);
    return envelopeToString(ResponseEnvelope::wrap(result, objectId));
  });

  // qt.ui.wheel - a queued mouse-wheel or trackpad scroll at a widget or graphics item.
  m_handler->RegisterMethod(QStringLiteral("qt.ui.wheel"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    QString objectId = p[QStringLiteral("objectId")].toString();

    QJsonObject result = handleUiWheel(p);
    return envelopeToString(ResponseEnvelope::wrap(result, objectId));
  });

  // qt.ui.mouseDown / mouseMove / mouseUp - a held-button gesture (a drag that can be observed
  // mid-way). The press targets an item or widget; moves and the release are pixel deltas from it.
  m_handler->RegisterMethod(
      QStringLiteral("qt.ui.mouseDown"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        return envelopeToString(
            ResponseEnvelope::wrap(handleUiMouseDown(p), p[QStringLiteral("objectId")].toString()));
      });
  m_handler->RegisterMethod(
      QStringLiteral("qt.ui.mouseMove"), [](const QString& params) -> QString {
        return envelopeToString(ResponseEnvelope::wrap(handleUiMouseMove(parseParams(params))));
      });
  m_handler->RegisterMethod(QStringLiteral("qt.ui.mouseUp"), [](const QString& params) -> QString {
    return envelopeToString(ResponseEnvelope::wrap(handleUiMouseUp(parseParams(params))));
  });

  // qt.ui.touch - one frame of touchscreen input: the fingers down after it, by id.
#ifdef QTPILOT_HAS_TOUCH
  m_handler->RegisterMethod(QStringLiteral("qt.ui.touch"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    return envelopeToString(
        ResponseEnvelope::wrap(handleUiTouch(p), p[QStringLiteral("objectId")].toString()));
  });
#else
  // Nothing to do but say why: a stub that only throws, so no compiler sees code after it.
  m_handler->RegisterMethod(QStringLiteral("qt.ui.touch"), [](const QString&) -> QString {
    throw JsonRpcException(JsonRpcError::kInvalidParams, QStringLiteral("qt.ui.touch needs Qt 6"),
                           QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.ui.touch")}});
  });
#endif

  // qt.ui.clickItem - select/click/edit an item by itemPath (string[]) or path (int[]).
  m_handler->RegisterMethod(
      QStringLiteral("qt.ui.clickItem"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QObject* obj = resolveObjectParam(p, QStringLiteral("qt.ui.clickItem"));
        QString objectId = p[QStringLiteral("objectId")].toString();

        const bool hasPath = p.contains(QStringLiteral("path"));
        const bool hasItemPath = p.contains(QStringLiteral("itemPath"));
        if (hasPath == hasItemPath) {
          throw JsonRpcException(
              JsonRpcError::kInvalidParams,
              QStringLiteral("Exactly one of 'path' or 'itemPath' is required"),
              QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.ui.clickItem")}});
        }

        auto* view = qobject_cast<QAbstractItemView*>(obj);
        auto* combo = view ? nullptr : qobject_cast<QComboBox*>(obj);
        QAbstractItemModel* model = nullptr;
        if (view) {
          model = view->model();
        } else if (combo) {
          model = combo->model();
        }

        if (!model) {
          throw JsonRpcException(ErrorCode::kNotAModel,
                                 QStringLiteral("Object is not a view or combo box with a model"),
                                 QJsonObject{{QStringLiteral("objectId"), objectId},
                                             {QStringLiteral("className"),
                                              QString::fromUtf8(obj->metaObject()->className())}});
        }

        const int column = p[QStringLiteral("column")].toInt(0);
        const QString action = p[QStringLiteral("action")].toString(QStringLiteral("click"));

        // Early column validation — must happen before path resolution so that
        // e.g. combo boxes (single column) report kInvalidColumn rather than
        // kItemNotFound when caller passes a column > 0.
        {
          // For top-level column count we query the root's columns. Specific
          // parent levels may have differing columnCount() but this upper bound
          // is what the caller expressed intent against.
          const int rootCols = combo ? 1 : model->columnCount(QModelIndex());
          if (column < 0 || column >= rootCols) {
            throw JsonRpcException(
                ErrorCode::kInvalidColumn,
                QStringLiteral("Column %1 out of range (columnCount=%2)").arg(column).arg(rootCols),
                QJsonObject{{QStringLiteral("column"), column},
                            {QStringLiteral("columnCount"), rootCols}});
          }
        }

        // Resolve the row-identity index.
        QModelIndex rowTarget;
        QJsonObject notFoundDetail;

        if (hasPath) {
          QList<int> rowPath;
          QJsonArray pathArr = p[QStringLiteral("path")].toArray();
          for (const QJsonValue& v : pathArr)
            rowPath.append(v.toInt());
          auto pathRes = ModelNavigator::pathToIndexExpected(model, rowPath);
          if (!pathRes || (!pathRes->isValid() && !rowPath.isEmpty())) {
            int failedSegment = pathRes ? 0 : pathRes.error();
            QModelIndex walk;
            for (int i = 0; i < failedSegment; ++i) {
              ModelNavigator::ensureFetched(model, walk);
              walk = model->index(rowPath[i], 0, walk);
            }
            ModelNavigator::ensureFetched(model, walk);
            QJsonArray partial;
            for (int i = 0; i < failedSegment; ++i)
              partial.append(rowPath[i]);
            notFoundDetail =
                QJsonObject{{QStringLiteral("mode"), QStringLiteral("row")},
                            {QStringLiteral("failedSegment"), failedSegment},
                            {QStringLiteral("requestedRow"), rowPath.value(failedSegment, -1)},
                            {QStringLiteral("availableRows"), model->rowCount(walk)},
                            {QStringLiteral("partialPath"), partial}};
          } else {
            rowTarget = *pathRes;
          }
        } else {
          QStringList itemPath;
          QJsonArray ipArr = p[QStringLiteral("itemPath")].toArray();
          for (const QJsonValue& v : ipArr)
            itemPath.append(v.toString());
          auto textRes =
              ModelNavigator::textPathToIndexExpected(model, itemPath, Qt::DisplayRole, column);
          if (!textRes || (!textRes->isValid() && !itemPath.isEmpty())) {
            int failedSegment = textRes ? 0 : textRes.error();
            QJsonArray partial;
            QModelIndex walk;
            for (int i = 0; i < failedSegment; ++i) {
              ModelNavigator::ensureFetched(model, walk);
              const int rows = model->rowCount(walk);
              for (int r = 0; r < rows; ++r) {
                const QModelIndex cell = model->index(r, column, walk);
                if (model->data(cell, Qt::DisplayRole).toString() == itemPath[i]) {
                  partial.append(r);
                  walk = model->index(r, 0, walk);
                  break;
                }
              }
            }
            notFoundDetail =
                QJsonObject{{QStringLiteral("mode"), QStringLiteral("text")},
                            {QStringLiteral("failedSegment"), failedSegment},
                            {QStringLiteral("segmentText"), itemPath.value(failedSegment)},
                            {QStringLiteral("partialPath"), partial}};
          } else {
            rowTarget = *textRes;
          }
        }

        if (!rowTarget.isValid()) {
          throw JsonRpcException(ErrorCode::kItemNotFound, QStringLiteral("Item not found"),
                                 notFoundDetail);
        }

        // Validate action column. QComboBox is single-column.
        const int colCount = combo ? 1 : model->columnCount(rowTarget.parent());
        if (column < 0 || column >= colCount) {
          throw JsonRpcException(
              ErrorCode::kInvalidColumn,
              QStringLiteral("Column %1 out of range (columnCount=%2)").arg(column).arg(colCount),
              QJsonObject{{QStringLiteral("column"), column},
                          {QStringLiteral("columnCount"), colCount}});
        }

        // Everything below runs application code -- signal handlers, and the
        // event processing InputSimulator does after delivering input -- that
        // may destroy the view, the model or the target row. (A transient
        // popup editor commits on the click it was waiting for and tears its
        // list view and model down.) So snapshot the row now, hold the targets
        // in guards, and re-check them after every step that can run app code.
        const auto rowData = [&](QAbstractItemModel* m, const QModelIndex& idx) {
          QJsonObject row = ModelNavigator::indexToRowData(m, idx, {Qt::DisplayRole});
          row[QStringLiteral("found")] = true;
          row[QStringLiteral("action")] = action;
          if (hasItemPath)
            row[QStringLiteral("itemPath")] = p[QStringLiteral("itemPath")];
          return row;
        };
        const QJsonObject before = rowData(model, rowTarget);

        const QPointer<QAbstractItemView> safeView(view);
        const QPointer<QComboBox> safeCombo(combo);
        const QPointer<QAbstractItemModel> safeModel(model);
        const QPersistentModelIndex target(
            model->index(rowTarget.row(), column, rowTarget.parent()));
        // safeModel first: a persistent index is never consulted on a dead model.
        const auto alive = [&]() {
          return safeModel && target.isValid() && (safeView || safeCombo);
        };
        // A surviving target reports the row as it is after the action; a
        // destroyed one reports the snapshot and the step it died in.
        const auto finish = [&](const char* destroyedDuring) {
          QJsonObject result = before;
          if (destroyedDuring) {
            result[QStringLiteral("targetDestroyed")] = true;
            result[QStringLiteral("destroyedDuring")] = QString::fromLatin1(destroyedDuring);
          } else {
            result = rowData(safeModel, target);
          }
          return envelopeToString(ResponseEnvelope::wrap(result, objectId));
        };

        if (combo) {
          // Combo boxes: length-1 paths only; actions collapse to setCurrentIndex.
          if (action == QStringLiteral("edit")) {
            QJsonArray pathOut;
            pathOut.append(rowTarget.row());
            throw JsonRpcException(ErrorCode::kNotEditable,
                                   QStringLiteral("QComboBox cells are not inline-editable"),
                                   QJsonObject{{QStringLiteral("path"), pathOut},
                                               {QStringLiteral("editColumn"), column}});
          }
          if (action == QStringLiteral("select") || action == QStringLiteral("click") ||
              action == QStringLiteral("doubleClick")) {
            safeCombo->setCurrentIndex(target.row());
            if (!alive())
              return finish("setCurrentIndex");
          } else {
            throw JsonRpcException(
                JsonRpcError::kInvalidParams, QStringLiteral("Unknown action: %1").arg(action),
                QJsonObject{{QStringLiteral("action"), action},
                            {QStringLiteral("validActions"),
                             QJsonArray{QStringLiteral("select"), QStringLiteral("click"),
                                        QStringLiteral("doubleClick")}}});
          }
        } else {
          const bool wantExpand =
              p.contains(QStringLiteral("expand")) ? p[QStringLiteral("expand")].toBool() : true;
          const bool wantScroll =
              p.contains(QStringLiteral("scroll")) ? p[QStringLiteral("scroll")].toBool() : true;
          if (wantExpand) {
            if (auto* treeView = qobject_cast<QTreeView*>(view)) {
              // Collected up front: an expand can reshape the tree under a walk.
              QList<QPersistentModelIndex> ancestors;
              for (QModelIndex anc = target.parent(); anc.isValid(); anc = anc.parent())
                ancestors.append(anc);
              for (const QPersistentModelIndex& anc : ancestors) {
                treeView->expand(anc);  // safeView is treeView, checked by alive()
                if (!alive())
                  return finish("expand");
              }
            }
          }
          if (wantScroll) {
            safeView->scrollTo(target);
            if (!alive())
              return finish("scrollTo");
          }

          const bool isClick = action == QStringLiteral("click");
          const bool isDoubleClick = action == QStringLiteral("doubleClick");
          if (action == QStringLiteral("select") || isClick || isDoubleClick) {
            safeView->setCurrentIndex(target);
            if (!alive())
              return finish("setCurrentIndex");
            if (isClick || isDoubleClick) {
              const QPoint center = safeView->visualRect(target).center();
              if (isClick) {
                InputSimulator::mouseClick(safeView->viewport(), InputSimulator::MouseButton::Left,
                                           center);
              } else {
                InputSimulator::mouseDoubleClick(safeView->viewport(),
                                                 InputSimulator::MouseButton::Left, center);
              }
              if (!alive())
                return finish(isClick ? "click" : "doubleClick");
            }
          } else if (action == QStringLiteral("edit")) {
            const int editColumn = p.contains(QStringLiteral("editColumn"))
                                       ? p[QStringLiteral("editColumn")].toInt()
                                       : column;
            if (editColumn < 0 || editColumn >= colCount) {
              throw JsonRpcException(ErrorCode::kInvalidColumn,
                                     QStringLiteral("editColumn %1 out of range (columnCount=%2)")
                                         .arg(editColumn)
                                         .arg(colCount),
                                     QJsonObject{{QStringLiteral("editColumn"), editColumn},
                                                 {QStringLiteral("columnCount"), colCount}});
            }
            const QModelIndex editIdx = safeModel->index(target.row(), editColumn, target.parent());
            if (!(safeModel->flags(editIdx) & Qt::ItemIsEditable)) {
              QJsonArray pathOut;
              for (QModelIndex w = editIdx; w.isValid(); w = w.parent())
                pathOut.prepend(w.row());
              throw JsonRpcException(ErrorCode::kNotEditable,
                                     QStringLiteral("Cell is not editable"),
                                     QJsonObject{{QStringLiteral("path"), pathOut},
                                                 {QStringLiteral("editColumn"), editColumn}});
            }
            const QPersistentModelIndex editTarget(editIdx);
            safeView->setCurrentIndex(editTarget);
            if (!alive() || !editTarget.isValid())
              return finish("setCurrentIndex");
            safeView->edit(editTarget);
            if (!alive() || !editTarget.isValid())
              return finish("edit");
          } else {
            throw JsonRpcException(
                JsonRpcError::kInvalidParams, QStringLiteral("Unknown action: %1").arg(action),
                QJsonObject{{QStringLiteral("action"), action},
                            {QStringLiteral("validActions"),
                             QJsonArray{QStringLiteral("select"), QStringLiteral("click"),
                                        QStringLiteral("doubleClick"), QStringLiteral("edit")}}});
          }
        }

        return finish(nullptr);
      });

  // qt.ui.screenshot
  m_handler->RegisterMethod(
      QStringLiteral("qt.ui.screenshot"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        auto target = tryResolveScreenshotTarget(p, QStringLiteral("qt.ui.screenshot"));
        if (!target) {
          throw target.error();
        }
        QString objectId = p[QStringLiteral("objectId")].toString();

        const bool fullWindow = p.value(QStringLiteral("fullWindow")).toBool(false);
        // const: a non-const operator[] would insert the keys it reads, and
        // turn an absent region into a present one.
        const QJsonObject region = p.value(QStringLiteral("region")).toObject();
        const QRect rect(region[QStringLiteral("x")].toInt(), region[QStringLiteral("y")].toInt(),
                         region[QStringLiteral("width")].toInt(),
                         region[QStringLiteral("height")].toInt());

        QByteArray base64;
        if (QWidget* widget = target->widget) {
          if (fullWindow) {
            base64 = Screenshot::captureWindow(widget);
          } else if (!region.isEmpty()) {
            base64 = Screenshot::captureRegion(widget, rect);
          } else {
            base64 = Screenshot::captureWidget(widget);
          }
        }
#ifdef QTPILOT_HAS_QUICK_CAPTURE
        else {
          // Qt Quick has no QWidget to grab(): render the QQuickWindow offscreen
          // and, for an item, crop to it. A region is relative to the target,
          // as it is for a widget -- window coordinates for a window, item
          // coordinates for an item.
          try {
            if (QQuickWindow* window = target->quickWindow) {
              base64 = region.isEmpty() ? Screenshot::captureWindow(window)
                                        : Screenshot::captureRegion(window, rect);
            } else if (fullWindow) {
              base64 = Screenshot::captureWindow(target->item->window());
            } else if (!region.isEmpty()) {
              base64 = Screenshot::captureItemRegion(target->item, QRectF(rect));
            } else {
              base64 = Screenshot::captureItem(target->item);
            }
          } catch (const std::exception& e) {
            throw JsonRpcException(ErrorCode::kScreenCaptureError, QString::fromUtf8(e.what()),
                                   QJsonObject{{QStringLiteral("objectId"), objectId}});
          }
        }
#endif

        QJsonObject result;
        result[QStringLiteral("image")] = QString::fromLatin1(base64);
        return envelopeToString(ResponseEnvelope::wrap(result, objectId));
      });

  // qt.ui.geometry
  m_handler->RegisterMethod(QStringLiteral("qt.ui.geometry"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    QString objectId = p[QStringLiteral("objectId")].toString();

    // A QGraphicsView scene item is a QObject but never a QWidget, so the widget
    // path used to reject it -- leaving its on-screen position knowable only by
    // calibrating the view transform by hand. Map it through its view(s) instead.
    QObject* obj = resolveObjectParam(p, QStringLiteral("qt.ui.geometry"));
    // Resolved up front on both paths: a viewObjectId that the widget path
    // cannot use is a caller error, not something to drop on the floor.
    QGraphicsView* view =
        resolveViewParam(p, QStringLiteral("viewObjectId"), QStringLiteral("qt.ui.geometry"));

    if (auto* item = qobject_cast<QGraphicsObject*>(obj)) {
      // A view that does not render this item's scene would silently produce a
      // null rect -- indistinguishable from "not on screen yet". Name the views
      // the item does have instead.
      QGraphicsScene* scene = item->scene();
      if (view && (!scene || !scene->views().contains(view))) {
        QJsonArray candidates;
        if (scene) {
          const QList<QGraphicsView*> sceneViews = scene->views();
          for (QGraphicsView* candidate : sceneViews) {
            candidates.append(ObjectRegistry::instance()->objectId(candidate));
          }
        }
        throw JsonRpcException(
            JsonRpcError::kInvalidParams,
            QStringLiteral("viewObjectId does not render this item's scene: %1")
                .arg(p[QStringLiteral("viewObjectId")].toString()),
            QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.ui.geometry")},
                        {QStringLiteral("objectId"), objectId},
                        {QStringLiteral("views"), candidates}});
      }

      QJsonObject geo = HitTest::graphicsItemGeometry(item, view);
      return envelopeToString(ResponseEnvelope::wrap(geo, objectId));
    }

    if (view) {
      throw JsonRpcException(
          JsonRpcError::kInvalidParams,
          QStringLiteral("viewObjectId is only meaningful when objectId names a "
                         "QGraphicsObject; %1 is not one")
              .arg(objectId),
          QJsonObject{
              {QStringLiteral("method"), QStringLiteral("qt.ui.geometry")},
              {QStringLiteral("objectId"), objectId},
              {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}});
    }

#ifdef QTPILOT_HAS_QML
    if (auto* item = qobject_cast<QQuickItem*>(obj)) {
      QJsonObject geo = HitTest::itemGeometry(item);
      return envelopeToString(ResponseEnvelope::wrap(geo, objectId));
    }
#endif

    // Cast the object already in hand rather than re-resolving the same id:
    // a registry miss falls back to a full tree search, so resolving twice can
    // mean walking the tree twice for every widget geometry call.
    auto* widget = qobject_cast<QWidget*>(obj);
    if (!widget) {
      throw JsonRpcException(
          ErrorCode::kObjectNotWidget, QStringLiteral("Object is not a widget: %1").arg(objectId),
          QJsonObject{
              {QStringLiteral("objectId"), objectId},
              {QStringLiteral("className"), QString::fromUtf8(obj->metaObject()->className())}});
    }
    QJsonObject geo = HitTest::widgetGeometry(widget);
    return envelopeToString(ResponseEnvelope::wrap(geo, objectId));
  });

  // qt.ui.hitTest
  m_handler->RegisterMethod(QStringLiteral("qt.ui.hitTest"), [](const QString& params) -> QString {
    auto p = parseParams(params);

    // Scoped form: x/y are viewport coordinates of the named QGraphicsView, and
    // the search runs inside its scene. Callers that already know the view want
    // this; it also avoids QApplication::widgetAt, which is unreliable headless.
    QGraphicsView* view =
        resolveViewParam(p, QStringLiteral("viewObjectId"), QStringLiteral("qt.ui.hitTest"));

    const double x = requireCoordinate(p, QStringLiteral("x"), QStringLiteral("qt.ui.hitTest"));
    const double y = requireCoordinate(p, QStringLiteral("y"), QStringLiteral("qt.ui.hitTest"));

    if (view) {
      // Keep the object, do not look it up again by id: the round trip costs a
      // registry search that can miss for an untracked item, which is the only
      // reason a "className": "unknown" was ever reachable here.
      QGraphicsObject* item = HitTest::graphicsItemAt(view, QPointF(x, y));
      if (!item) {
        throw JsonRpcException(
            ErrorCode::kObjectNotFound,
            QStringLiteral("No scene item found at viewport point (%1, %2)").arg(x).arg(y),
            QJsonObject{
                {QStringLiteral("x"), x},
                {QStringLiteral("y"), y},
                {QStringLiteral("viewObjectId"), p[QStringLiteral("viewObjectId")].toString()}});
      }
      QJsonObject result;
      result[QStringLiteral("objectId")] = ObjectRegistry::instance()->objectId(item);
      result[QStringLiteral("className")] = QString::fromUtf8(item->metaObject()->className());
      result[QStringLiteral("viewObjectId")] = p[QStringLiteral("viewObjectId")].toString();
      return envelopeToString(ResponseEnvelope::wrap(result));
    }

    // Global form: screen coordinates, rounded to the pixel grid the widget
    // hit test works in.
    const QPoint globalPos(qRound(x), qRound(y));
    QString foundId = HitTest::widgetIdAt(globalPos);
#ifdef QTPILOT_HAS_QML
    if (foundId.isEmpty()) {
      foundId = HitTest::quickItemIdAt(globalPos);
    }
#endif
    if (foundId.isEmpty()) {
      throw JsonRpcException(ErrorCode::kObjectNotFound,
                             QStringLiteral("No widget found at point (%1, %2)").arg(x).arg(y),
                             QJsonObject{{QStringLiteral("x"), x}, {QStringLiteral("y"), y}});
    }

    QObject* obj = ObjectRegistry::instance()->findById(foundId);
    QJsonObject result;
    result[QStringLiteral("objectId")] = foundId;
    result[QStringLiteral("className")] =
        obj ? QString::fromUtf8(obj->metaObject()->className()) : QStringLiteral("unknown");
    return envelopeToString(ResponseEnvelope::wrap(result));
  });
}

// ============================================================================
// Name map: qt.names.*
// ============================================================================

void NativeModeApi::registerNameMapMethods() {
  // qt.names.register
  m_handler->RegisterMethod(
      QStringLiteral("qt.names.register"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString name = p[QStringLiteral("name")].toString();
        QString path = p[QStringLiteral("path")].toString();

        if (name.isEmpty() || path.isEmpty()) {
          throw JsonRpcException(
              JsonRpcError::kInvalidParams,
              QStringLiteral("Missing required parameters: name, path"),
              QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.names.register")}});
        }

        SymbolicNameMap::instance()->registerName(name, path);
        QJsonObject result;
        result[QStringLiteral("ok")] = true;
        return envelopeToString(ResponseEnvelope::wrap(result));
      });

  // qt.names.unregister
  m_handler->RegisterMethod(
      QStringLiteral("qt.names.unregister"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        QString name = p[QStringLiteral("name")].toString();

        if (name.isEmpty()) {
          throw JsonRpcException(
              JsonRpcError::kInvalidParams, QStringLiteral("Missing required parameter: name"),
              QJsonObject{{QStringLiteral("method"), QStringLiteral("qt.names.unregister")}});
        }

        SymbolicNameMap::instance()->unregisterName(name);
        QJsonObject result;
        result[QStringLiteral("ok")] = true;
        return envelopeToString(ResponseEnvelope::wrap(result));
      });

  // qt.names.list
  m_handler->RegisterMethod(QStringLiteral("qt.names.list"),
                            [](const QString& /*params*/) -> QString {
                              QJsonObject names = SymbolicNameMap::instance()->allNames();
                              return envelopeToString(ResponseEnvelope::wrap(names));
                            });

  // qt.names.validate
  m_handler->RegisterMethod(QStringLiteral("qt.names.validate"),
                            [](const QString& /*params*/) -> QString {
                              QJsonArray validations = SymbolicNameMap::instance()->validateNames();
                              return envelopeToString(ResponseEnvelope::wrap(validations));
                            });

  // qt.names.load
  m_handler->RegisterMethod(QStringLiteral("qt.names.load"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    auto res =
        requireStringParam(p, QStringLiteral("filePath"), QStringLiteral("qt.names.load"))
            .and_then([](const QString& filePath) {
              return SymbolicNameMap::instance()->loadFromFileExpected(filePath).transform_error(
                  [&](const QString& err) {
                    return JsonRpcException(ErrorCode::kNameMapLoadError, err,
                                            QJsonObject{{QStringLiteral("filePath"), filePath}});
                  });
            })
            .transform([]() {
              QJsonObject names = SymbolicNameMap::instance()->allNames();
              QJsonObject result;
              result[QStringLiteral("ok")] = true;
              result[QStringLiteral("count")] = names.size();
              return envelopeToString(ResponseEnvelope::wrap(result));
            });

    if (!res) {
      throw res.error();
    }
    return *res;
  });

  // qt.names.save
  m_handler->RegisterMethod(QStringLiteral("qt.names.save"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    auto res =
        requireStringParam(p, QStringLiteral("filePath"), QStringLiteral("qt.names.save"))
            .and_then([](const QString& filePath) {
              return SymbolicNameMap::instance()->saveToFileExpected(filePath).transform_error(
                  [&](const QString& err) {
                    return JsonRpcException(ErrorCode::kNameMapLoadError, err,
                                            QJsonObject{{QStringLiteral("filePath"), filePath}});
                  });
            })
            .transform([]() {
              QJsonObject result;
              result[QStringLiteral("ok")] = true;
              return envelopeToString(ResponseEnvelope::wrap(result));
            });

    if (!res) {
      throw res.error();
    }
    return *res;
  });
}

// ============================================================================
// QML introspection: qt.qml.*
// ============================================================================

void NativeModeApi::registerQmlMethods() {
  // (No QML-specific methods: qt.objects.inspect with parts=["qml"] covers qml metadata.)
}

// ============================================================================
// Model/View introspection: qt.models.*
// ============================================================================

void NativeModeApi::registerModelMethods() {
  // qt.models.list - discover all QAbstractItemModel instances
  m_handler->RegisterMethod(QStringLiteral("qt.models.list"),
                            [](const QString& /*params*/) -> QString {
                              QJsonArray models = ModelNavigator::listModels();
                              return envelopeToString(ResponseEnvelope::wrap(models));
                            });

  // qt.models.data - fetch model data with pagination and role filtering
  m_handler->RegisterMethod(QStringLiteral("qt.models.data"), [](const QString& params) -> QString {
    auto p = parseParams(params);
    auto modelRes = tryResolveModelParam(p, QStringLiteral("qt.models.data"));
    if (!modelRes) {
      throw modelRes.error();
    }
    QAbstractItemModel* model = *modelRes;
    QString objectId = p[QStringLiteral("objectId")].toString();

    // Resolve parent path.
    QList<int> parentPath;
    QJsonArray parentArr = p[QStringLiteral("parent")].toArray();
    for (const QJsonValue& v : parentArr)
      parentPath.append(v.toInt());

    if (!parentPath.isEmpty()) {
      auto parentRes = ModelNavigator::pathToIndexExpected(model, parentPath);
      if (!parentRes || !parentRes->isValid()) {
        int failed = parentRes ? 0 : parentRes.error();
        // Compute available rows at the failure point for the error detail.
        QModelIndex walk;
        for (int i = 0; i < failed; ++i) {
          ModelNavigator::ensureFetched(model, walk);
          walk = model->index(parentPath[i], 0, walk);
        }
        ModelNavigator::ensureFetched(model, walk);
        throw JsonRpcException(
            ErrorCode::kInvalidParentPath,
            QStringLiteral("Parent path invalid at segment %1").arg(failed),
            QJsonObject{{QStringLiteral("path"), parentArr},
                        {QStringLiteral("failedSegment"), failed},
                        {QStringLiteral("availableRows"), model->rowCount(walk)}});
      }
    }

    int offset = p[QStringLiteral("offset")].toInt(0);
    int limit = p[QStringLiteral("limit")].toInt(-1);

    // Resolve roles parameter.
    QList<int> resolvedRoles;
    QJsonArray rolesParam = p[QStringLiteral("roles")].toArray();
    for (const QJsonValue& roleVal : rolesParam) {
      if (roleVal.isDouble()) {
        resolvedRoles.append(roleVal.toInt());
      } else if (roleVal.isString()) {
        QString roleName = roleVal.toString();
        auto roleRes = ModelNavigator::resolveRoleNameExpected(model, roleName);
        if (!roleRes) {
          throw JsonRpcException(
              ErrorCode::kModelRoleNotFound, QStringLiteral("Role not found: %1").arg(roleName),
              QJsonObject{{QStringLiteral("roleName"), roleName},
                          {QStringLiteral("availableRoles"), ModelNavigator::getRoleNames(model)}});
        }
        resolvedRoles.append(*roleRes);
      }
    }

    QJsonObject data =
        ModelNavigator::getModelData(model, parentPath, offset, limit, resolvedRoles);
    return envelopeToString(ResponseEnvelope::wrap(data, objectId));
  });

  // qt.models.search - recursive value search with match modes (lazy-aware)
  m_handler->RegisterMethod(
      QStringLiteral("qt.models.search"), [](const QString& params) -> QString {
        auto p = parseParams(params);
        auto modelRes = tryResolveModelParam(p, QStringLiteral("qt.models.search"));
        if (!modelRes) {
          throw modelRes.error();
        }
        QAbstractItemModel* model = *modelRes;
        QString objectId = p[QStringLiteral("objectId")].toString();

        // parent
        QList<int> parentPath;
        QJsonArray parentArr = p[QStringLiteral("parent")].toArray();
        for (const QJsonValue& v : parentArr)
          parentPath.append(v.toInt());

        QModelIndex parentIdx;
        if (!parentPath.isEmpty()) {
          auto parentRes = ModelNavigator::pathToIndexExpected(model, parentPath);
          if (!parentRes || !parentRes->isValid()) {
            int failed = parentRes ? 0 : parentRes.error();
            throw JsonRpcException(ErrorCode::kInvalidParentPath,
                                   QStringLiteral("Parent path invalid at segment %1").arg(failed),
                                   QJsonObject{{QStringLiteral("path"), parentArr},
                                               {QStringLiteral("failedSegment"), failed}});
          }
          parentIdx = *parentRes;
        }

        // opts
        ModelNavigator::FindOptions opts;
        opts.value = p[QStringLiteral("value")].toString();
        opts.column = p[QStringLiteral("column")].toInt(0);

        QJsonValue roleVal = p[QStringLiteral("role")];
        if (roleVal.isDouble()) {
          opts.role = roleVal.toInt();
        } else {
          QString roleName = roleVal.toString(QStringLiteral("display"));
          auto roleRes = ModelNavigator::resolveRoleNameExpected(model, roleName);
          if (!roleRes) {
            throw JsonRpcException(
                ErrorCode::kModelRoleNotFound, QStringLiteral("Role not found: %1").arg(roleName),
                QJsonObject{
                    {QStringLiteral("roleName"), roleName},
                    {QStringLiteral("availableRoles"), ModelNavigator::getRoleNames(model)}});
          }
          opts.role = *roleRes;
        }

        QString matchMode = p[QStringLiteral("match")].toString(QStringLiteral("contains"));
        if (matchMode == QStringLiteral("exact"))
          opts.match = ModelNavigator::MatchMode::Exact;
        else if (matchMode == QStringLiteral("contains"))
          opts.match = ModelNavigator::MatchMode::Contains;
        else if (matchMode == QStringLiteral("startsWith"))
          opts.match = ModelNavigator::MatchMode::StartsWith;
        else if (matchMode == QStringLiteral("endsWith"))
          opts.match = ModelNavigator::MatchMode::EndsWith;
        else if (matchMode == QStringLiteral("regex"))
          opts.match = ModelNavigator::MatchMode::Regex;
        else {
          throw JsonRpcException(JsonRpcError::kInvalidParams,
                                 QStringLiteral("Unknown match mode: %1").arg(matchMode),
                                 QJsonObject{{QStringLiteral("match"), matchMode}});
        }
        opts.maxHits = p[QStringLiteral("maxHits")].toInt(10);

        // Compile regex if needed.
        auto compileRes = ModelNavigator::compileFindOptionsExpected(opts);
        if (!compileRes) {
          throw JsonRpcException(ErrorCode::kInvalidRegex,
                                 QStringLiteral("Invalid regex: %1").arg(compileRes.error()),
                                 QJsonObject{{QStringLiteral("pattern"), opts.value},
                                             {QStringLiteral("error"), compileRes.error()}});
        }

        QJsonArray matches;
        bool truncated = ModelNavigator::findRecursive(model, parentIdx, opts, matches);

        QJsonObject result;
        result[QStringLiteral("matches")] = matches;
        result[QStringLiteral("count")] = matches.size();
        result[QStringLiteral("truncated")] = truncated;
        return envelopeToString(ResponseEnvelope::wrap(result, objectId));
      });
}

void NativeModeApi::releaseHeldMouse() {
  const HeldMouse held = s_heldMouse;
  s_heldMouse = HeldMouse{};
  if (held.target)
    InputSimulator::mouseRelease(held.target, held.button, held.last);
}

}  // namespace qtPilot
