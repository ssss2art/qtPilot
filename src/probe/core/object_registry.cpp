// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#include "core/object_registry.h"

#include "introspection/object_id.h"
#include "introspection/qml_inspector.h"

#include <atomic>
#include <cstring>  // std::strcmp (not transitively included on Qt5/gcc)
#include <mutex>

#include <QApplication>
#include <QCoreApplication>
#include <QDebug>
#include <QGlobalStatic>
#include <QGuiApplication>
#include <QThread>
#include <QWidget>
#include <QWindow>

// Qt private header for hook access
#include <private/qhooks_p.h>
#include <private/qobject_p.h>

namespace {

// Store previous callbacks for daisy-chaining (preserve GammaRay coexistence)
std::atomic<QHooks::AddQObjectCallback> g_previousAddCallback{nullptr};
std::atomic<QHooks::RemoveQObjectCallback> g_previousRemoveCallback{nullptr};

// Flag to track if hooks are installed
std::atomic<bool> g_hooksInstalled{false};

// Flag to indicate singleton is being created (guards against re-entry)
// Using std::atomic instead of thread_local to avoid TLS issues with injected DLLs
std::atomic<bool> g_singletonCreating{false};

// Set once the singleton has been fully constructed. After that, instance() takes a fast
// path that never touches g_singletonCreating. This is critical for correctness, not just
// speed: the object hooks skip (un)registration while g_singletonCreating is true, so if
// instance() toggled that flag on *every* call, a QObject destroyed on another thread
// during any instance() call would have its unregisterObject skipped — leaving a dangling
// pointer in m_objects that later crashes findAllByClassName. Only the genuine first
// construction needs the guard.
std::atomic<bool> g_singletonConstructed{false};

// Returns true if `meta` is `className` or derives from it. Walking the
// superclass chain makes className queries subclass-aware (e.g. searching
// "QPushButton" matches a custom MyButton : QPushButton), matching the
// documented behaviour of the search API.
bool metaInheritsClassName(const QMetaObject* meta, const QByteArray& className) {
  const char* target = className.constData();
  const auto targetLength = static_cast<size_t>(className.size());
  for (const QMetaObject* m = meta; m != nullptr; m = m->superClass()) {
    const char* name = m->className();
    if (!name) {
      continue;
    }
    if (std::strcmp(name, target) == 0) {
      return true;
    }
    // A type declared in QML is registered under its declared name plus an index
    // that changes between runs, so the generated form is not a name a caller can
    // write down. Accept the declared name as well, without making the generated
    // one stop working. Guarded on a cheap prefix test first: only a candidate
    // that could carry the suffix is worth converting.
    if (std::strncmp(name, target, targetLength) == 0 && name[targetLength] == '_' &&
        qtPilot::declaredTypeName(QString::fromLatin1(name)) == QLatin1String(target)) {
      return true;
    }
  }
  return false;
}

// Helper to recursively search subtree for objects matching className (subclass-aware)
// Accumulates matches into the reference parameter to avoid temporary QList allocations.
void findAllByClassNameHelper(const QByteArray& className, QObject* root, QList<QObject*>& result,
                              int depth = 0) {
  if (!root || depth > qtPilot::kMaxEffectiveDepth) {
    return;
  }
  if (metaInheritsClassName(root->metaObject(), className)) {
    result.append(root);
  }
  // effectiveChildren(), not children(): a root-scoped search has to mean the
  // same thing as "under this root in the tree". Walking QObject children alone
  // stopped dead at every QML delegate, so a scoped search returned nothing for
  // objects qt.objects.tree happily listed under that very root.
  const QList<QObject*> children = qtPilot::effectiveChildren(root);
  for (QObject* child : children) {
    findAllByClassNameHelper(className, child, result, depth + 1);
  }
}

/// @brief Recursive objectName search over the effective hierarchy.
///
/// Replaces QObject::findChildren(), which cannot be taught about visual
/// parentage and therefore could not see a named QML delegate.
QObject* findByObjectNameHelper(QObject* root, const QString& name, int depth = 0) {
  if (!root || depth > qtPilot::kMaxEffectiveDepth) {
    return nullptr;
  }
  const QList<QObject*> children = qtPilot::effectiveChildren(root);
  for (QObject* child : children) {
    if (!child) {
      continue;
    }
    if (child->objectName() == name) {
      return child;
    }
    if (QObject* found = findByObjectNameHelper(child, name, depth + 1)) {
      return found;
    }
  }
  return nullptr;
}

/// @brief Recursive effective hierarchy collector.
void collectEffectiveSubtreeHelper(QObject* root, QList<QObject*>& result, QSet<QObject*>& visited,
                                   int depth = 0) {
  if (!root || depth > qtPilot::kMaxEffectiveDepth || visited.contains(root)) {
    return;
  }
  visited.insert(root);
  result.append(root);
  const QList<QObject*> children = qtPilot::effectiveChildren(root);
  for (QObject* child : children) {
    collectEffectiveSubtreeHelper(child, result, visited, depth + 1);
  }
}

}  // namespace

// Hook callbacks - these are called by Qt for every QObject creation/destruction
// They must be minimal and thread-safe.

void qtpilotAddObjectHook(QObject* obj) {
  try {
    auto prevAdd = g_previousAddCallback.load(std::memory_order_acquire);
    // Guard against re-entry during ObjectRegistry singleton creation
    // When the singleton is being created, skip registration to avoid recursion
    if (g_singletonCreating.load(std::memory_order_acquire)) {
      // Chain to previous callback only
      if (prevAdd) {
        prevAdd(obj);
      }
      return;
    }

    // Register the object
    qtPilot::ObjectRegistry::instance()->registerObject(obj);

    // Chain to previous callback (e.g., GammaRay)
    if (prevAdd) {
      prevAdd(obj);
    }
  } catch (const std::exception& e) {
    fprintf(stderr, "[qtPilot] Exception caught in qtpilotAddObjectHook: %s\n", e.what());
  } catch (...) {
    fprintf(stderr, "[qtPilot] Unknown exception caught in qtpilotAddObjectHook\n");
  }
}

void qtpilotRemoveObjectHook(QObject* obj) {
  // First, and unconditionally: ID generation on this thread relies on hearing
  // about every destruction that happens while it runs.
  qtPilot::noteObjectDestroyed();
  try {
    auto prevRemove = g_previousRemoveCallback.load(std::memory_order_acquire);
    // Guard against re-entry during singleton creation
    if (g_singletonCreating.load(std::memory_order_acquire)) {
      if (prevRemove) {
        prevRemove(obj);
      }
      return;
    }

    // Unregister the object
    qtPilot::ObjectRegistry::instance()->unregisterObject(obj);

    // Chain to previous callback
    if (prevRemove) {
      prevRemove(obj);
    }
  } catch (const std::exception& e) {
    fprintf(stderr, "[qtPilot] Exception caught in qtpilotRemoveObjectHook: %s\n", e.what());
  } catch (...) {
    fprintf(stderr, "[qtPilot] Unknown exception caught in qtpilotRemoveObjectHook\n");
  }
}

namespace qtPilot {

// Thread-safe singleton storage using Q_GLOBAL_STATIC
Q_GLOBAL_STATIC(ObjectRegistry, s_objectRegistryInstance)

ObjectRegistry* ObjectRegistry::instance() {
  // Fast path: once constructed, never touch g_singletonCreating again. Toggling it on
  // every call opens a race where a QObject destroyed on another thread mid-call has its
  // unregisterObject skipped (the remove hook honors g_singletonCreating), stranding a
  // dangling pointer in m_objects.
  if (g_singletonConstructed.load(std::memory_order_acquire)) {
    return s_objectRegistryInstance();
  }

  // First construction: guard against re-entry from hook callbacks (the ObjectRegistry is
  // itself a QObject, so constructing it fires the AddQObject hook, which calls instance()).
  bool wasCreating = g_singletonCreating.exchange(true, std::memory_order_acq_rel);

  ObjectRegistry* inst = s_objectRegistryInstance();

  // Only clear/publish if we were the one who set it (the outermost, real constructor).
  if (!wasCreating) {
    g_singletonConstructed.store(true, std::memory_order_release);
    g_singletonCreating.store(false, std::memory_order_release);
  }

  return inst;
}

void ObjectRegistry::setClientConnected(bool connected) {
  // No mutex needed: this is a plain atomic flag read by registerObject() on any thread.
  m_clientConnected.store(connected, std::memory_order_relaxed);
}

void ObjectRegistry::setLifecycleNotificationsEnabled(bool enabled) {
  m_lifecycleNotificationsEnabled.store(enabled, std::memory_order_relaxed);
}

bool ObjectRegistry::lifecycleNotificationsEnabled() const {
  return m_lifecycleNotificationsEnabled.load(std::memory_order_relaxed);
}

ObjectRegistry::ObjectRegistry() : QObject(nullptr) {
  // Log creation for debugging - use fprintf to avoid potential qDebug issues
  // during singleton initialization
  fprintf(stderr, "[qtPilot] ObjectRegistry created\n");
}

ObjectRegistry::~ObjectRegistry() {
  // CRITICAL: Uninstall hooks before destroying the registry
  // Otherwise, object destructions during our destruction will call
  // into unregisterObject on a partially-destroyed object
  uninstallObjectHooks();

  fprintf(stderr, "[qtPilot] ObjectRegistry destroyed\n");
}

void ObjectRegistry::registerObject(QObject* obj) {
  if (!obj) {
    return;
  }

  // Don't register during destruction
  if (s_objectRegistryInstance.isDestroyed()) {
    return;
  }

  {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    m_objects.insert(obj);
  }

  // Defer all ID computation and notifications unless a client is actually connected.
  // Until then the pull-based native API reads m_objects directly and objectId()
  // computes IDs lazily on demand, so injection stays O(1) per object even when the
  // target builds a very large object graph at startup (thousands of QObjects).
  if (!m_clientConnected.load(std::memory_order_relaxed)) {
    return;
  }

  // Only queue objectAdded if lifecycle notifications are enabled.
  // This prevents flooding the Qt main-thread event loop with thousands
  // of lambdas during startup object storms when lifecycle events are disabled.
  if (!m_lifecycleNotificationsEnabled.load(std::memory_order_relaxed)) {
    return;
  }

  // A client is connected and listening: push a live objectAdded notification.
  // The hierarchical ID and objectName-change tracking are established lazily on
  // first objectId() query (see objectId()), so nothing else is done here. Posted via
  // QueuedConnection because the hook fires mid-construction — objectName/parent
  // may not be set yet, and slots must run on the main thread.
  if (QCoreApplication::instance()) {
    // QPointer safely detects destruction before the queued lambda runs; a raw-pointer
    // m_objects check is insufficient because a freed address can be reused.
    QPointer<QObject> weak(obj);
    QMetaObject::invokeMethod(
        this,
        [this, weak]() {
          QObject* obj = weak.data();
          if (!obj) {
            return;  // Object was destroyed before this lambda ran
          }
          {
            std::unique_lock<std::recursive_mutex> lock(m_mutex);
            if (!m_objects.contains(obj)) {
              return;
            }
          }
          emit objectAdded(obj);
        },
        Qt::QueuedConnection);
  }
}

void ObjectRegistry::unregisterObject(QObject* obj) {
  if (!obj) {
    return;
  }

  // Don't try to modify the set during destruction - it may already be
  // in an inconsistent state
  if (s_objectRegistryInstance.isDestroyed()) {
    return;
  }

  {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    m_objects.remove(obj);
    m_nameTracked.remove(obj);

    // Remove from ID maps using cached ID (don't regenerate)
    QString id = m_objectToId.take(obj);
    if (!id.isEmpty()) {
      m_idToObject.remove(id);

      // Clean up alias entries that point to this object's current ID
      auto aliasIt = m_oldToNewId.begin();
      while (aliasIt != m_oldToNewId.end()) {
        if (aliasIt.value() == id || aliasIt.key() == id) {
          aliasIt = m_oldToNewId.erase(aliasIt);
        } else {
          ++aliasIt;
        }
      }
    }
  }

  // Emit signal on main thread (skip if no event loop or during shutdown,
  // or if lifecycle notifications are disabled to prevent event-loop flooding)
  if (QCoreApplication::instance() &&
      m_lifecycleNotificationsEnabled.load(std::memory_order_relaxed)) {
    QMetaObject::invokeMethod(
        this, [this, obj]() { emit objectRemoved(obj); }, Qt::QueuedConnection);
  }
}

qtPilot::expected<QObject*, QString> ObjectRegistry::findByObjectNameExpected(const QString& name,
                                                                              QObject* root) {
  if (name.isEmpty()) {
    return qtPilot::unexpected(QStringLiteral("Object name is empty"));
  }

  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  if (root) {
    if (root->objectName() == name) {
      return root;
    }
    QObject* found = findByObjectNameHelper(root, name);
    if (found) {
      return found;
    }
    return qtPilot::unexpected(QStringLiteral("Object with name '%1' not found under root '%2'")
                                   .arg(name, root->objectName()));
  }

  for (QObject* obj : std::as_const(m_objects)) {
    if (obj && obj->objectName() == name) {
      return obj;
    }
  }
  return qtPilot::unexpected(
      QStringLiteral("Object with name '%1' not found in registry").arg(name));
}

QObject* ObjectRegistry::findByObjectName(const QString& name, QObject* root) {
  auto res = findByObjectNameExpected(name, root);
  return res.has_value() ? *res : nullptr;
}

QList<QObject*> ObjectRegistry::findAllByClassName(const QString& className, QObject* root) {
  std::unique_lock<std::recursive_mutex> lock(m_mutex);
  QList<QObject*> result;
  const QByteArray classNameBytes = className.toLatin1();

  if (root) {
    findAllByClassNameHelper(classNameBytes, root, result);
    return result;
  }

  // Search all tracked objects (subclass-aware)
  for (QObject* obj : std::as_const(m_objects)) {
    if (obj && metaInheritsClassName(obj->metaObject(), classNameBytes)) {
      result.append(obj);
    }
  }
  return result;
}

void ObjectRegistry::ensureNameTrackingLocked(QObject* obj) {
  // Caller holds m_mutex. Walk from obj up to the root, wiring an objectNameChanged
  // refresh on each ancestor not yet tracked. The full walk (rather than breaking at the
  // first tracked ancestor) keeps tracking correct across reparenting; depth is small, so
  // the cost is negligible and paid only once per object across its lifetime.
  // effectiveParent(), not parent(): a delegate's cached ID embeds its VISUAL
  // ancestors' segments, so those are the ancestors whose renames must trigger a
  // refresh. The QObject-only walk terminated immediately at any delegate.
  int depth = 0;
  for (QObject* node = obj; node != nullptr && depth <= kMaxEffectiveDepth;
       node = effectiveParent(node), ++depth) {
    if (m_nameTracked.contains(node)) {
      continue;
    }
    // Only objects this thread owns. A connect() to another thread's object races
    // that thread's destructor: ~QObject clears an object's connections before it
    // reaches the removal hook, so a connection made in between is never cleared.
    // Ancestors share their child's thread, so there is nothing further up either.
    if (node->thread() != QThread::currentThread()) {
      break;
    }
    // An object being destroyed by this thread -- reached from an event loop
    // pumped inside its destructor -- has already had its connections cleared.
    if (QObjectPrivate::get(node)->wasDeleted) {
      continue;
    }
    m_nameTracked.insert(node);

    QObject* target = node;
    // QueuedConnection: the slot runs on the registry's (main) thread and re-locks the
    // mutex, so it must not run synchronously inside this locked section.
    connect(
        target, &QObject::objectNameChanged, this,
        [this, target]() {
          {
            std::unique_lock<std::recursive_mutex> lock(m_mutex);
            if (!m_objects.contains(target)) {
              return;
            }
          }
          refreshObjectId(target);
          refreshDescendantIds(target);
        },
        Qt::QueuedConnection);
  }
}

QList<QObject*> ObjectRegistry::allObjects(QObject* root) {
  std::unique_lock<std::recursive_mutex> lock(m_mutex);
  if (!root) {
    return m_objects.values();
  }
  QList<QObject*> result;
  QSet<QObject*> visited;
  collectEffectiveSubtreeHelper(root, result, visited);
  return result;
}

OwnedObjects ObjectRegistry::collectOwned(const ObjectFilter& filter, QObject* root) {
  std::unique_lock<std::recursive_mutex> lock(m_mutex);
  const QByteArray classNameBytes = filter.className.toLatin1();
  QThread* const here = QThread::currentThread();

  OwnedObjects result;
  auto keep = [&](QObject* obj) {
    if (!obj) {
      return;
    }
    // Reading a foreign object's thread affinity is the one look it gets: its
    // memory stays valid while we hold the lock, since its removal hook waits.
    if (obj->thread() != here) {
      ++result.skippedForeignThread;
      return;
    }
    // Ours, so nothing else can be changing it. It may still be mid-destruction
    // if this runs in an event loop pumped from inside a destructor.
    if (QObjectPrivate::get(obj)->wasDeleted) {
      return;
    }
    if (!classNameBytes.isEmpty() && !metaInheritsClassName(obj->metaObject(), classNameBytes)) {
      return;
    }
    if (!filter.objectName.isEmpty() && obj->objectName() != filter.objectName) {
      return;
    }
    if (filter.objectNamePattern.isActive() &&
        !filter.objectNamePattern.matches(obj->objectName())) {
      return;
    }
    result.objects.append(QPointer<QObject>(obj));
  };

  if (!root) {
    for (QObject* obj : std::as_const(m_objects)) {
      keep(obj);
    }
    return result;
  }

  // A QObject's children share its thread, so a subtree of an owned root is ours.
  QList<QObject*> subtree;
  QSet<QObject*> visited;
  collectEffectiveSubtreeHelper(root, subtree, visited);
  for (QObject* obj : std::as_const(subtree)) {
    keep(obj);
  }
  return result;
}

int ObjectRegistry::objectCount() const {
  std::unique_lock<std::recursive_mutex> lock(m_mutex);
  // qsizetype -> int, stated explicitly for the stricter iOS warning set.
  return static_cast<int>(m_objects.size());
}

bool ObjectRegistry::contains(QObject* obj) const {
  std::unique_lock<std::recursive_mutex> lock(m_mutex);
  return m_objects.contains(obj);
}

QString ObjectRegistry::allocateUniqueIdLocked(const QString& baseId, QObject* obj) {
  // Caller holds m_mutex.
  //
  // One definition, because the three copies this replaces had drifted into two
  // different algorithms: one used the persistent counter below, the other two
  // restarted at 1 and probed upward. Restarting is wrong twice over -- it is
  // O(N) per collision (so O(N^2) to register N colliding siblings, paid on the
  // startup scan), and it REUSES a suffix once the previous holder is destroyed,
  // so a stale id a client is still holding silently starts resolving to a
  // different object. The counter is monotonic per base id and never reused.
  if (baseId.isEmpty()) {
    return baseId;
  }
  const QObject* existing = m_idToObject.value(baseId).data();
  if (!m_idToObject.contains(baseId) || !existing || existing == obj) {
    return baseId;
  }

  int& next = m_idCollisionCounter[baseId];
  QString uniqueId;
  do {
    uniqueId = baseId + QStringLiteral("~") + QString::number(++next);
  } while (m_idToObject.contains(uniqueId));
  return uniqueId;
}

QString ObjectRegistry::objectId(QObject* obj) {
  if (!obj) {
    return QString();
  }

  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  // Return cached ID if available
  auto it = m_objectToId.constFind(obj);
  if (it != m_objectToId.constEnd()) {
    return it.value();
  }

  // Not cached yet. With deferred registration, tracked objects don't get an ID until
  // first inspected — so compute it now (construction is complete, so objectName/parent
  // are stable) and cache it. Caching here is what keeps findById() correct: a client can
  // only ever hold an ID we handed out, and handing one out populates m_idToObject.
  QString id = generateObjectId(obj);
  // Empty when an object was destroyed while the ID was built -- possibly obj.
  // Nothing to cache, and obj must not be touched again.
  if (id.isEmpty()) {
    return id;
  }

  // Only cache IDs for objects we actually track; untracked objects get a transient ID.
  if (!m_objects.contains(obj)) {
    return id;
  }

  id = allocateUniqueIdLocked(id, obj);

  m_objectToId.insert(obj, id);
  m_idToObject.insert(id, QPointer<QObject>(obj));

  // Now that this object is being introspected, keep its cached ID fresh if objectName
  // changes post-construction — for the object itself and its ancestors (a child's ID
  // embeds its parents' path segments). Done lazily here so never-queried objects cost
  // nothing at registration time.
  ensureNameTrackingLocked(obj);
  return id;
}

qtPilot::expected<QObject*, QString> ObjectRegistry::findByIdExpected(const QString& id) {
  if (id.isEmpty()) {
    return qtPilot::unexpected(QStringLiteral("Object identifier is empty"));
  }

  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  // Look up in cached map first
  auto it = m_idToObject.constFind(id);
  if (it != m_idToObject.constEnd()) {
    QObject* obj = it.value().data();
    if (obj) {
      return obj;
    }
    // Object was deleted but entry remains - clean it up
    m_idToObject.remove(id);
  }

  // Check if this is a stale ID that was refreshed
  auto aliasIt = m_oldToNewId.constFind(id);
  if (aliasIt != m_oldToNewId.constEnd()) {
    auto newIt = m_idToObject.constFind(aliasIt.value());
    if (newIt != m_idToObject.constEnd()) {
      QObject* obj = newIt.value().data();
      if (obj) {
        return obj;
      }
    }
  }

  // Fall back to tree search using object_id module
  return findByObjectIdExpected(id);
}

QObject* ObjectRegistry::findById(const QString& id) {
  auto res = findByIdExpected(id);
  return res.has_value() ? *res : nullptr;
}

void ObjectRegistry::refreshObjectId(QObject* obj) {
  if (!obj) {
    return;
  }

  QString oldId;
  QString newId;

  {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_objects.contains(obj)) {
      return;
    }

    oldId = m_objectToId.value(obj);
    newId = generateObjectId(obj);

    if (oldId == newId) {
      return;  // No change
    }

    newId = allocateUniqueIdLocked(newId, obj);

    // Update maps
    m_idToObject.remove(oldId);
    m_objectToId.insert(obj, newId);
    m_idToObject.insert(newId, QPointer<QObject>(obj));

    // Store alias for backward compatibility. Also update any existing
    // aliases that pointed to oldId so we don't need chain-following.
    if (!oldId.isEmpty()) {
      for (auto it = m_oldToNewId.begin(); it != m_oldToNewId.end(); ++it) {
        if (it.value() == oldId) {
          it.value() = newId;
        }
      }
      m_oldToNewId.insert(oldId, newId);
    }
  }

  // Emit outside the lock to avoid deadlocks in connected slots
  if (QCoreApplication::instance()) {
    emit objectIdChanged(obj, oldId, newId);
  }
}

void ObjectRegistry::refreshDescendantIds(QObject* obj) {
  IdGenerationScope idScope;
  refreshDescendantIdsImpl(obj, 0);
}

void ObjectRegistry::refreshDescendantIdsImpl(QObject* obj, int depth) {
  if (!obj || depth > kMaxEffectiveDepth) {
    return;
  }

  // effectiveChildren() to match scanExistingObjects() and generateObjectId().
  // The invariant worth stating: any walk that PRODUCES ids and any walk that
  // INVALIDATES them must enumerate children the same way, or a rename leaves
  // permanently stale cached ids behind with no alias to redirect them.
  const QList<QObject*> children = effectiveChildren(obj);
  for (QObject* child : children) {
    refreshObjectId(child);
    refreshDescendantIdsImpl(child, depth + 1);
  }
}

void ObjectRegistry::scanExistingObjects(QObject* root) {
  // One scope for the whole scan: this runs on the application's main thread during
  // Probe::initialize() and generates an id for every pre-existing object, which is
  // the single largest sibling-scan workload in the probe.
  IdGenerationScope idScope;
  QSet<QObject*> visited;
  scanExistingObjectsImpl(root, visited, 0);
}

void ObjectRegistry::scanAllExistingObjects() {
  QCoreApplication* app = QCoreApplication::instance();
  if (!app) {
    return;
  }
  scanExistingObjects(app);

  if (auto* guiApp = qobject_cast<QGuiApplication*>(app)) {
    for (QWindow* window : guiApp->allWindows()) {
      scanExistingObjects(window);
    }
  }

  // Top-level WIDGETS are roots for the same reason top-level windows are: a
  // parentless QWidget is not a QObject child of the application, so walking the
  // app reaches neither it nor anything beneath it. Without this a widgets
  // application exposes almost nothing to search, because its window is built in
  // main() before the probe attaches and the creation hook never sees it.
  //
  // Not filtered on visibility: a hidden dialog is still a legitimate search
  // target, and scanExistingObjects() is idempotent -- already-tracked objects
  // are skipped, so overlapping roots cost a walk, not a duplicate.
  if (qobject_cast<QApplication*>(app)) {
    const auto topLevelWidgets = QApplication::topLevelWidgets();
    for (QWidget* widget : topLevelWidgets) {
      scanExistingObjects(widget);
    }
  }
}

void ObjectRegistry::scanExistingObjectsImpl(QObject* root, QSet<QObject*>& visited, int depth) {
  if (!root || depth > kMaxEffectiveDepth) {
    return;
  }
  // The visited set is what makes this terminate. The effective hierarchy is not
  // guaranteed acyclic (see kMaxEffectiveDepth), and the tracked-object check
  // below only skips REGISTRATION -- it never stopped the descent, so a cycle
  // would recurse until the host application's stack overflowed. It also stops a
  // diamond from being walked twice.
  if (visited.contains(root)) {
    return;
  }
  visited.insert(root);

  // Register this object if not already tracked
  {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_objects.contains(root)) {
      m_objects.insert(root);
      // Hierarchical ID computation and objectNameChanged tracking are deferred
      // until the object is actually introspected (via objectId()). This keeps startup
      // scanning O(1) per object even for applications with tens of thousands of QObjects.
    }
  }

  // Recursively process children.
  //
  // effectiveChildren() rather than children(): objects already built by the
  // time the probe starts are only ever found by this scan, and QML delegates
  // hang off a visual parent with no QObject parent. Walking QObject children
  // alone left every pre-existing delegate untracked, which is worse than
  // merely absent from the tree -- objectId() hands an untracked object a
  // TRANSIENT id that it deliberately does not cache, so the id a client got
  // back from a hit test could never be resolved again.
  const QList<QObject*> children = effectiveChildren(root);
  for (QObject* child : children) {
    scanExistingObjectsImpl(child, visited, depth + 1);
  }
}

void installObjectHooks() {
  if (g_hooksInstalled.load(std::memory_order_acquire)) {
    qWarning() << "[qtPilot] Object hooks already installed";
    return;
  }

  // Verify hook version compatibility
  // qtHookData[QHooks::HookDataVersion] contains the version number
  quintptr hookVersion = qtHookData[QHooks::HookDataVersion];
  if (hookVersion < 1) {
    qWarning() << "[qtPilot] qtHookData version too old:" << hookVersion;
    return;
  }

  qDebug() << "[qtPilot] Installing object hooks (qtHookData version:" << hookVersion << ")";

  // Save existing callbacks for daisy-chaining
  auto prevAdd = reinterpret_cast<QHooks::AddQObjectCallback>(qtHookData[QHooks::AddQObject]);
  auto prevRemove =
      reinterpret_cast<QHooks::RemoveQObjectCallback>(qtHookData[QHooks::RemoveQObject]);

  g_previousAddCallback.store(prevAdd, std::memory_order_release);
  g_previousRemoveCallback.store(prevRemove, std::memory_order_release);

  if (prevAdd) {
    qDebug() << "[qtPilot] Daisy-chaining to existing AddQObject hook";
  }
  if (prevRemove) {
    qDebug() << "[qtPilot] Daisy-chaining to existing RemoveQObject hook";
  }

  // Install our callbacks
  qtHookData[QHooks::AddQObject] = reinterpret_cast<quintptr>(&qtpilotAddObjectHook);
  qtHookData[QHooks::RemoveQObject] = reinterpret_cast<quintptr>(&qtpilotRemoveObjectHook);

  g_hooksInstalled.store(true, std::memory_order_release);
  qDebug() << "[qtPilot] Object hooks installed successfully";
}

void uninstallObjectHooks() {
  if (!g_hooksInstalled.exchange(false, std::memory_order_acq_rel)) {
    return;
  }

  qDebug() << "[qtPilot] Uninstalling object hooks";

  // Restore previous callbacks (or nullptr)
  auto prevAdd = g_previousAddCallback.exchange(nullptr, std::memory_order_acq_rel);
  auto prevRemove = g_previousRemoveCallback.exchange(nullptr, std::memory_order_acq_rel);

  qtHookData[QHooks::AddQObject] = reinterpret_cast<quintptr>(prevAdd);
  qtHookData[QHooks::RemoveQObject] = reinterpret_cast<quintptr>(prevRemove);

  qDebug() << "[qtPilot] Object hooks uninstalled";
}

}  // namespace qtPilot
