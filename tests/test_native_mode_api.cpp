// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#include "api/error_codes.h"
#include "api/native_mode_api.h"
#include "api/symbolic_name_map.h"
#include "common/parked_on_worker.h"
#include "common/qt_matchers.h"
#include "core/object_registry.h"
#include "core/object_resolver.h"
#include "introspection/signal_monitor.h"
#include "transport/jsonrpc_handler.h"

#include <array>
#include <atomic>

#include <QApplication>
#include <QDialog>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QShortcut>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>
#include <QtTest>

using namespace qtPilot;
using namespace qtPilot::test;

namespace {

class DoubleClickProbeWidget : public QWidget {
  Q_OBJECT
 public:
  using QWidget::QWidget;

 signals:
  void doubleClicked();

 protected:
  void mouseDoubleClickEvent(QMouseEvent* event) override {
    emit doubleClicked();
    QWidget::mouseDoubleClickEvent(event);
  }
};

/// @brief Reading `armed` deletes whatever `victim` points at.
///
/// Stands in for application code that runs while a search is walking: a
/// property getter that tears objects down, or one that pumps a nested event
/// loop in which something else does. `victim` may be the object itself.
class TripwireObject : public QObject {
  Q_OBJECT
  Q_PROPERTY(int armed READ armed)

 public:
  using QObject::QObject;
  QPointer<QObject> victim;

  int armed() const {
    delete victim.data();
    return 1;
  }
};

/// @brief Its `text` getter deletes the object -- the property ID generation
/// reads for any object without an objectName.
class TextTripwire : public QObject {
  Q_OBJECT
  Q_PROPERTY(QString text READ text)

 public:
  using QObject::QObject;
  QString text() const {
    delete this;
    return QStringLiteral("gone");
  }
};

/// @brief Its `text` getter deletes whatever `victim` points at.
class SiblingKiller : public QObject {
  Q_OBJECT
  Q_PROPERTY(QString text READ text)

 public:
  using QObject::QObject;
  QPointer<QObject> victim;
  QString text() const {
    delete victim.data();
    return QStringLiteral("killer");
  }
};

/// @brief Its getter waits for a worker thread that creates a QObject.
///
/// Every QObject construction passes through the registry's creation hook,
/// which takes the registry lock; a getter run while the search held that lock
/// would wait forever for a worker that is itself waiting for the lock.
class WaitsOnWorker : public QObject {
  Q_OBJECT
  Q_PROPERTY(bool workerFinished READ workerFinished)

 public:
  using QObject::QObject;
  bool workerFinished() const {
    QThread* worker = QThread::create([] { QObject scratch; });
    worker->start();
    const bool finished = worker->wait(2000);
    if (!finished) {
      worker->wait();  // the lock is released once this getter returns
    }
    delete worker;
    return finished;
  }
};

/// @brief Exposes how many connections a signal has, for asserting there are none.
class ReceiverCounter : public QObject {
 public:
  using QObject::QObject;
  using QObject::receivers;
};

/// @brief Records what its slot was called with, and how often.
class PointerSink : public QObject {
  Q_OBJECT

 public:
  using QObject::QObject;
  int calls = 0;

 public slots:
  void take(QObject* /*target*/) { ++calls; }
};

}  // namespace

/// @brief Integration tests for the complete Native Mode API (qt.* methods).
///
/// Tests all 7 API domains end-to-end through the JSON-RPC handler:
/// system, objects, properties, methods, signals, ui, names.
/// Also verifies ResponseEnvelope format, ObjectResolver multi-style
/// resolution, and structured error responses.
/// A window its first key press removes, as Escape removes a dialog.
class ClosesOnKeyWindow final : public QWindow {
 protected:
  void keyPressEvent(QKeyEvent*) override { deleteLater(); }
};

class TestNativeModeApi : public QObject {
  Q_OBJECT

 private slots:
  void treeIncludesTopLevelWidgets();
  void searchFindsPreExistingTopLevelWidget();
  void initTestCase();
  void cleanupTestCase();
  void init();
  void cleanup();

  // Response Envelope
  void testResponseEnvelope();

  // System methods
  void testPing();
  void testPingIdentifiesProcess();
  void testVersion();
  void testSync();

  // Object discovery (qt.objects.*)
  void testObjectsTree();
  void testObjectsTreeNonExistentRootThrows();
  void testObjectsInspect();
  void testInspectDefaultInfoOnly();
  void testInspectPropertiesPart();
  void testInspectPropertiesDeclaredOnly();
  void testInspectPropertiesPropertyName();
  void testInspectAllAlias();
  void testInspectUnknownPartError();
  void testInspectInvalidPartsTypeThrows();
  void testInspectModelPartNullForNonModel();
  void testInspectGeometryPartOnWidget();
  void testObjectsSearchByClassName();
  void testObjectsSearchByObjectName();
  void testObjectsSearchByObjectNamePattern();
  void testObjectsSearchRefusesNameAndPatternTogether();
  void testObjectNamePatternIsAGlobOverNamesNotPaths();
  void testObjectNamePatternTakesAnyLiteralAndSet();
  void testObjectsSearchRefusesAnInvalidPattern();
  void testObjectsSearchByProperties();
  void testObjectsSearchEmptyFilters();
  void testObjectsSearchByRootOnly();
  void testObjectsSearchNonExistentRootThrows();
  void testObjectsSearchByRootOnlySubtreeIsolation();
  void testObjectsSearchParamAliases();
  void testObjectsSearchLimitTruncation();
  void testObjectsSearchSkipsSiblingDestroyedByPropertyGetter();
  void testObjectsSearchSkipsObjectThatDestroysItselfWhenRead();
  void testObjectsSearchSurvivesObjectsDyingOnAnotherThread();
  void testObjectsSearchSkipsObjectDestroyedWhileItsIdIsBuilt();
  void testObjectsSearchSurvivesASiblingDestroyedWhileAnIdIsBuilt();
  void testObjectsSearchTruncatedIsExactWithPropertyFilters();
  void testObjectsSearchRunsGettersWithoutHoldingTheRegistry();
  void testObjectsSearchLeavesOtherThreadsObjectsAlone();
  void testObjectsSearchRefusesARootOnAnotherThread();
  void testObjectIdDoesNotConnectToAnotherThreadsObject();

  // Properties (qt.properties.*)
  void testPropertiesGetSet();

  // Methods (qt.methods.*)
  void testMethodsInvoke();
  void testMethodsInvokeDeferredReturnsBeforeTheSlotRuns();
  void testMethodsInvokeDeferredStillRejectsAnUnknownMethod();
  void testMethodsInvokeDeferredDropsTheCallWhenAnArgumentDies();
  void testMethodsInvokeDeferredRefusesAnotherThreadsObject();

  // Signals (qt.signals.*)
  void testSignalsSubscribeUnsubscribe();
  void testSignalsSetLifecycle();

  // Events (qt.events.*)
  void testEventsStartAndStop();

  // UI (qt.ui.*)
  void testUiGeometry();
  void testUiScreenshot();
  void testUiClick();
  void testUiDoubleClick();
  void testUiSendKeys();
  void testUiSendKeysWindowSystemRunsTheShortcutMap();
  void testUiSendKeysWindowSystemLetsTheFocusWidgetOverride();
  void testUiSendKeysWindowSystemReachesAWindowThatIsNotActive();
  void testUiSendKeysRefusesAnUnknownRoute();
  void testUiSendKeysWindowSystemToAWindowKeepsItsFocus();
  void testUiSendKeysWindowSystemWithNoTargetGoesToTheFocusWindow();
  void testUiSendKeysWindowSystemWithNoTargetGoesToAModalDialogOverTheFocusWindow();
  void testUiSendKeysWindowSystemTextWithModifiersRunsTheShortcutMap();
  void testUiSendKeysWindowSystemRefusesSequenceWithModifiers();
  void testUiSendKeysRefusesAnUnknownRouteBeforeLookingForATarget();
  void testUiSendKeysWindowSystemRefusesANonVisualObject();
  void testUiSendKeysWindowSystemRefusesAWidgetThatWasNeverShown();
  void testUiSendKeysWindowSystemSurvivesAKeyThatDestroysItsWindow();
  void testUiSendKeysWindowSystemStopsWhenTheTextDestroysItsWindow();
  void testUiSendKeysDirectRouteByNameIsTheDefault();
  void testApiUiSendKeysTextDestroysWidgetBeforeSequence();

  // Name map (qt.names.*)
  void testNamesRegisterAndList();
  void testNamesUnregister();
  void testNamesValidate();
  void testNamesSaveAndLoad();

  // ObjectResolver multi-style
  void testNumericIdResolution();
  void testSymbolicNameResolution();
  void testResolveExpectedMonadic();
  void testSymbolicNameMapExpectedMonadic();

  // Error handling
  void testErrorCodesAreUnique();
  void testStructuredErrorMissingObjectId();
  void testStructuredErrorObjectNotFound();

  // QWidget lifecycle and modal regressions
  void testDynamicWidgetCreationAndDestructionSafety();
  void testModalDialogWidgetInteraction();

 private:
  /// @brief Make a JSON-RPC call and return the full parsed response object.
  QJsonObject callRaw(const QString& method, const QJsonObject& params);

  /// @brief Make a JSON-RPC call and return the envelope result (unwrapped from JSON-RPC).
  /// The envelope has {result, meta} structure.
  QJsonObject callEnvelope(const QString& method, const QJsonObject& params);

  /// @brief Make a JSON-RPC call and return the inner result value from the envelope.
  QJsonValue callResult(const QString& method, const QJsonObject& params);

  /// @brief Make a JSON-RPC call expecting an error, return the error object.
  QJsonObject callExpectError(const QString& method, const QJsonObject& params);

  JsonRpcHandler* m_handler = nullptr;
  NativeModeApi* m_api = nullptr;
  QWidget* m_testWindow = nullptr;
  QPushButton* m_testButton = nullptr;
  QPushButton* m_testButton2 = nullptr;
  QLineEdit* m_testLineEdit = nullptr;
  int m_requestId = 1;
};

void TestNativeModeApi::initTestCase() {
  installObjectHooks();
}

void TestNativeModeApi::cleanupTestCase() {
  uninstallObjectHooks();
}

void TestNativeModeApi::init() {
  m_handler = new JsonRpcHandler(this);
  m_api = new NativeModeApi(m_handler, this);

  // Create test widget tree
  m_testWindow = new QWidget();
  m_testWindow->setObjectName("testWindow");

  QVBoxLayout* layout = new QVBoxLayout(m_testWindow);

  m_testButton = new QPushButton("Test Button", m_testWindow);
  m_testButton->setObjectName("testBtn");
  layout->addWidget(m_testButton);

  m_testButton2 = new QPushButton("Other Button", m_testWindow);
  m_testButton2->setObjectName("otherBtn");
  m_testButton2->setEnabled(false);
  layout->addWidget(m_testButton2);

  m_testLineEdit = new QLineEdit(m_testWindow);
  m_testLineEdit->setObjectName("testLineEdit");
  layout->addWidget(m_testLineEdit);

  m_testWindow->show();
  QApplication::processEvents();

  // Register widgets with ObjectRegistry
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
}

void TestNativeModeApi::cleanup() {
  // Clear numeric IDs and name map entries before destroying objects
  ObjectResolver::clearNumericIds();

  // Clean up name map entries added during test
  auto* nameMap = SymbolicNameMap::instance();
  QJsonObject names = nameMap->allNames();
  for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
    nameMap->unregisterName(it.key());
  }

  delete m_testWindow;
  m_testWindow = nullptr;
  m_testButton = nullptr;
  m_testButton2 = nullptr;
  m_testLineEdit = nullptr;

  delete m_api;
  m_api = nullptr;
  delete m_handler;
  m_handler = nullptr;
}

QJsonObject TestNativeModeApi::callRaw(const QString& method, const QJsonObject& params) {
  QJsonObject request;
  request["jsonrpc"] = "2.0";
  request["method"] = method;
  request["params"] = params;
  request["id"] = m_requestId++;

  QString requestStr = QString::fromUtf8(QJsonDocument(request).toJson(QJsonDocument::Compact));
  QString responseStr = m_handler->HandleMessage(requestStr);

  const QJsonDocument doc = QJsonDocument::fromJson(responseStr.toUtf8());
  return doc.isObject() ? doc.object() : QJsonObject();
}

QJsonObject TestNativeModeApi::callEnvelope(const QString& method, const QJsonObject& params) {
  QJsonObject response = callRaw(method, params);
  // The JSON-RPC result field contains the envelope string that was parsed
  // Actually, HandleMessage wraps the method return (a JSON string) as result.
  // The result is the serialized envelope. We need to parse it.
  QJsonValue resultVal = response["result"];

  // HandleMessage uses CreateSuccessResponse which does:
  //   {"jsonrpc":"2.0","id":N,"result":<raw string>}
  // where the raw string is the envelope JSON. Since CreateSuccessResponse
  // does string interpolation, the result is already a parsed JSON object.
  if (resultVal.isObject()) {
    return resultVal.toObject();
  }
  // Should not happen for envelope-wrapped responses
  return QJsonObject();
}

QJsonValue TestNativeModeApi::callResult(const QString& method, const QJsonObject& params) {
  QJsonObject envelope = callEnvelope(method, params);
  return envelope["result"];
}

QJsonObject TestNativeModeApi::callExpectError(const QString& method, const QJsonObject& params) {
  QJsonObject response = callRaw(method, params);
  return response["error"].toObject();
}

// ========================================================================
// Response Envelope Tests
// ========================================================================

void TestNativeModeApi::testResponseEnvelope() {
  // Call qt.ping and verify envelope structure
  QJsonObject envelope = callEnvelope("qt.ping", QJsonObject());

  QEXPECT_THAT(envelope, AllOf(HasJsonField("result"), HasJsonField("meta")));

  QJsonObject meta = envelope["meta"].toObject();
  QEXPECT_THAT(meta, HasJsonField("timestamp"));
  // timestamp should be a positive integer (milliseconds since epoch)
  qint64 ts = static_cast<qint64>(meta["timestamp"].toDouble());
  QEXPECT_THAT(ts, Gt(0));
}

// ========================================================================
// System Tests
// ========================================================================

void TestNativeModeApi::testPing() {
  QJsonValue result = callResult("qt.ping", QJsonObject());
  QEXPECT_THAT(result.isObject(), IsTrue());

  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj, AllOf(HasJsonField("pong", Eq(true)), HasJsonField("eventLoopLatency")));
  QEXPECT_THAT(static_cast<qint64>(obj["timestamp"].toDouble()), Gt(0));
  QEXPECT_THAT(static_cast<qint64>(obj["eventLoopLatency"].toDouble()), Ge(0));
}

void TestNativeModeApi::testPingIdentifiesProcess() {
  // A client that reached the wrong process must be able to tell from the ping.
  QJsonObject obj = callResult("qt.ping", QJsonObject()).toObject();

  QEXPECT_THAT(obj,
               AllOf(HasJsonField("appName", QStrEq(QCoreApplication::applicationName())),
                     HasJsonField("appVersion", QStrEq(QCoreApplication::applicationVersion())),
                     HasJsonField("executable", QStrEq(QCoreApplication::applicationFilePath())),
                     HasJsonField("qtVersion", QStrEq(QString::fromLatin1(qVersion())))));
  QEXPECT_THAT(static_cast<qint64>(obj["pid"].toDouble()), Eq(QCoreApplication::applicationPid()));
}

void TestNativeModeApi::testVersion() {
  QJsonValue result = callResult("qt.version", QJsonObject());
  QEXPECT_THAT(result.isObject(), IsTrue());

  QJsonObject obj = result.toObject();
  QEXPECT_THAT(
      obj,
      AllOf(HasJsonField("version", QIsNotEmpty()), HasJsonField("protocol", QStrEq("jsonrpc-2.0")),
            HasJsonField("name", QStrEq("qtPilot")), HasJsonField("mode", QStrEq("native")),
            HasJsonField("deprecated", JsonArrayContains(QStrEq("qtpilot.*")))));
}

void TestNativeModeApi::testSync() {
  bool clicked = false;
  QMetaObject::Connection conn =
      connect(m_testButton, &QPushButton::clicked, [&clicked]() { clicked = true; });

  QString buttonId = ObjectRegistry::instance()->objectId(m_testButton);
  QJsonObject clickParams;
  clickParams[QStringLiteral("objectId")] = buttonId;
  QJsonObject clickResult = callResult("qt.ui.click", clickParams).toObject();
  QVERIFY(clickResult["ok"].toBool());
  QVERIFY(clickResult["deferred"].toBool());

  QJsonValue syncResultVal = callResult("qt.sync", QJsonObject());
  QVERIFY(syncResultVal.isObject());
  QJsonObject syncResult = syncResultVal.toObject();
  QVERIFY(syncResult["synced"].toBool());
  QVERIFY(syncResult["timestamp"].toDouble() > 0);
  QVERIFY(syncResult["elapsedMs"].toDouble() >= 0);

  QVERIFY(clicked);
  disconnect(conn);
}

// ========================================================================
// Object Discovery Tests
// ========================================================================

void TestNativeModeApi::testObjectsTree() {
  QJsonValue result = callResult("qt.objects.tree", QJsonObject{{"maxDepth", 2}});
  QEXPECT_THAT(result.isObject(), IsTrue());

  QJsonObject tree = result.toObject();
  // Tree should have some structure - at least children or className
  QEXPECT_THAT(tree,
               AnyOf(HasJsonField("children"), HasJsonField("className"), HasJsonField("id")));
}

void TestNativeModeApi::testObjectsInspect() {
  // Get objectId directly from ObjectRegistry
  QString objectId = ObjectRegistry::instance()->objectId(m_testButton);
  QEXPECT_THAT(objectId, QIsNotEmpty());

  // Inspect
  QJsonValue result =
      callResult("qt.objects.inspect", QJsonObject{{"objectId", objectId}, {"parts", "all"}});
  QEXPECT_THAT(result.isObject(), IsTrue());

  QJsonObject inspected = result.toObject();
  QEXPECT_THAT(
      inspected,
      AllOf(HasJsonField("info", HasJsonField("className", QStrEq("QPushButton"))),
            HasJsonField("properties", QIsNotEmpty()), HasJsonField("methods", QIsNotEmpty()),
            HasJsonField("signals", QIsNotEmpty())));
}

void TestNativeModeApi::testInspectDefaultInfoOnly() {
  auto* w = new QLabel(QStringLiteral("inspTest"), m_testWindow);
  w->setObjectName(QStringLiteral("inspTarget"));
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  QString id = ObjectRegistry::instance()->objectId(w);

  QJsonObject params;
  params[QStringLiteral("objectId")] = id;
  QJsonValue result = callResult("qt.objects.inspect", params);

  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj, AllOf(HasJsonField("info"), DoesNotHaveJsonField("properties"),
                          DoesNotHaveJsonField("methods"), DoesNotHaveJsonField("signals"),
                          DoesNotHaveJsonField("qml"), DoesNotHaveJsonField("geometry"),
                          DoesNotHaveJsonField("model")));
}

void TestNativeModeApi::testInspectPropertiesPart() {
  auto* w = new QLabel(QStringLiteral("propTest"), m_testWindow);
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  QString id = ObjectRegistry::instance()->objectId(w);

  QJsonObject params;
  params[QStringLiteral("objectId")] = id;
  QJsonArray parts;
  parts.append(QStringLiteral("properties"));
  params[QStringLiteral("parts")] = parts;
  QJsonValue result = callResult("qt.objects.inspect", params);

  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj, AllOf(HasJsonField("properties", QIsNotEmpty()), DoesNotHaveJsonField("info")));
}

void TestNativeModeApi::testInspectPropertiesDeclaredOnly() {
  QString id = ObjectRegistry::instance()->objectId(m_testButton);

  QJsonObject params;
  params[QStringLiteral("objectId")] = id;
  params[QStringLiteral("parts")] = QStringLiteral("properties");
  params[QStringLiteral("declaredOnly")] = true;

  QJsonValue result = callResult("qt.objects.inspect", params);
  QJsonObject obj = result.toObject();
  QJsonArray props = obj[QStringLiteral("properties")].toArray();

  bool foundText = false;
  bool foundPalette = false;
  for (const QJsonValue& val : props) {
    QString name = val.toObject()[QStringLiteral("name")].toString();
    if (name == QStringLiteral("text"))
      foundText = true;
    if (name == QStringLiteral("palette"))
      foundPalette = true;
  }
  QEXPECT_THAT(foundText, IsTrue());
  QEXPECT_THAT(foundPalette, IsFalse());
}

void TestNativeModeApi::testInspectPropertiesPropertyName() {
  QString id = ObjectRegistry::instance()->objectId(m_testButton);

  QJsonObject params;
  params[QStringLiteral("objectId")] = id;
  params[QStringLiteral("parts")] = QStringLiteral("properties");
  params[QStringLiteral("propertyName")] = QStringLiteral("text");

  QJsonValue result = callResult("qt.objects.inspect", params);
  QJsonObject obj = result.toObject();
  QJsonArray props = obj[QStringLiteral("properties")].toArray();

  QEXPECT_THAT(props.size(), Eq(1));
  QEXPECT_THAT(props.at(0).toObject()[QStringLiteral("name")].toString(), QStrEq("text"));
}

void TestNativeModeApi::testInspectAllAlias() {
  auto* w = new QLabel(QStringLiteral("allTest"), m_testWindow);
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  QString id = ObjectRegistry::instance()->objectId(w);

  QJsonObject params;
  params[QStringLiteral("objectId")] = id;
  params[QStringLiteral("parts")] = QStringLiteral("all");
  QJsonValue result = callResult("qt.objects.inspect", params);

  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj, AllOf(HasJsonField("info"), HasJsonField("properties"), HasJsonField("methods"),
                          HasJsonField("signals"), HasJsonField("qml"), HasJsonField("geometry"),
                          HasJsonField("model")));
}

void TestNativeModeApi::testInspectUnknownPartError() {
  auto* w = new QLabel(QStringLiteral("errTest"), m_testWindow);
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  QString id = ObjectRegistry::instance()->objectId(w);

  QJsonObject params;
  params[QStringLiteral("objectId")] = id;
  QJsonArray parts;
  parts.append(QStringLiteral("bogus"));
  params[QStringLiteral("parts")] = parts;
  QJsonObject error = callExpectError("qt.objects.inspect", params);
  QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(ErrorCode::kInvalidField))));
  QEXPECT_THAT(ErrorCode::kInvalidField, Ne(ErrorCode::kNotGraphicsView));
}

void TestNativeModeApi::testInspectModelPartNullForNonModel() {
  auto* w = new QLabel(QStringLiteral("nullModelTest"), m_testWindow);
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  QString id = ObjectRegistry::instance()->objectId(w);

  QJsonObject params;
  params[QStringLiteral("objectId")] = id;
  QJsonArray parts;
  parts.append(QStringLiteral("model"));
  params[QStringLiteral("parts")] = parts;
  QJsonValue result = callResult("qt.objects.inspect", params);

  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj, HasJsonField("model"));
  QEXPECT_THAT(obj["model"].isNull(), IsTrue());
}

void TestNativeModeApi::testInspectGeometryPartOnWidget() {
  auto* w = new QLabel(QStringLiteral("geomTest"), m_testWindow);
  w->resize(100, 50);
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  QString id = ObjectRegistry::instance()->objectId(w);

  QJsonObject params;
  params[QStringLiteral("objectId")] = id;
  QJsonArray parts;
  parts.append(QStringLiteral("geometry"));
  params[QStringLiteral("parts")] = parts;
  QJsonValue result = callResult("qt.objects.inspect", params);

  QJsonObject geom = result.toObject()[QStringLiteral("geometry")].toObject();
  QEXPECT_THAT(geom, AllOf(HasJsonField("width", Eq(100)), HasJsonField("height", Eq(50)),
                           HasJsonField("visible")));
}

void TestNativeModeApi::testObjectsSearchByClassName() {
  auto* widget = new QPushButton(QStringLiteral("test"), m_testWindow);
  widget->setObjectName(QStringLiteral("searchTarget"));
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);

  QJsonObject params;
  params[QStringLiteral("className")] = QStringLiteral("QPushButton");
  QJsonValue result = callResult("qt.objects.search", params);

  QEXPECT_THAT(result.isObject(), IsTrue());
  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj,
               AllOf(HasJsonField("objects"), HasJsonField("count"), HasJsonField("truncated")));
  QJsonArray objects = obj[QStringLiteral("objects")].toArray();
  QEXPECT_THAT(objects.size(), Ge(1));

  QEXPECT_THAT(objects,
               JsonArrayContains(AllOf(HasJsonField("objectName", QStrEq("searchTarget")),
                                       HasJsonField("className", QStrEq("QPushButton")),
                                       HasJsonField("objectId"), HasJsonField("numericId"))));
}

void TestNativeModeApi::testObjectsSearchByObjectName() {
  auto* w = new QLabel(QStringLiteral("hello"), m_testWindow);
  w->setObjectName(QStringLiteral("uniqueLabel42"));
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);

  QJsonObject params;
  params[QStringLiteral("objectName")] = QStringLiteral("uniqueLabel42");
  QJsonValue result = callResult("qt.objects.search", params);

  QJsonArray objects = result.toObject()[QStringLiteral("objects")].toArray();
  QEXPECT_THAT(objects.size(), Eq(1));
  QEXPECT_THAT(objects[0].toObject(), HasJsonField("objectName", QStrEq("uniqueLabel42")));
}

void TestNativeModeApi::testObjectsSearchByObjectNamePattern() {
  // A glob over the whole name: the rail's buttons share a prefix, never an exact name.
  for (const char* name :
       {"dvTabletRail_browser", "dvTabletRail_products", "dvTabletRailSurface"}) {
    auto* w = new QLabel(QStringLiteral("rail"), m_testWindow);
    w->setObjectName(QString::fromLatin1(name));
  }
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);

  QJsonObject params;
  params[QStringLiteral("objectNamePattern")] = QStringLiteral("dvTabletRail_*");
  QJsonArray objects =
      callResult("qt.objects.search", params).toObject()[QStringLiteral("objects")].toArray();
  QEXPECT_THAT(objects.size(), Eq(2));
  QEXPECT_THAT(objects,
               JsonArrayContains(HasJsonField("objectName", QStrEq("dvTabletRail_browser"))));
  QEXPECT_THAT(objects,
               JsonArrayContains(HasJsonField("objectName", QStrEq("dvTabletRail_products"))));

  params[QStringLiteral("objectNamePattern")] = QStringLiteral("*Rail_br?wser");
  objects = callResult("qt.objects.search", params).toObject()[QStringLiteral("objects")].toArray();
  QEXPECT_THAT(objects.size(), Eq(1));
}

void TestNativeModeApi::testObjectNamePatternIsAGlobOverNamesNotPaths() {
  // wildcardToRegularExpression's file-path rules kept `*` from crossing a `/` (and, on Windows,
  // a `\`): the same request found different objects by platform.
  for (const char* name : {"panel_a/b", "panel_c\\d", "panel*star", "panel_x"}) {
    auto* w = new QLabel(QStringLiteral("p"), m_testWindow);
    w->setObjectName(QString::fromLatin1(name));
  }
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  const auto names = [this](const QJsonObject& params) {
    QStringList found;
    for (const QJsonValue& o :
         callResult("qt.objects.search", params).toObject()[QStringLiteral("objects")].toArray()) {
      found << o.toObject()[QStringLiteral("objectName")].toString();
    }
    found.sort();
    return found;
  };

  QCOMPARE(names({{QStringLiteral("objectNamePattern"), QStringLiteral("panel*")}}),
           (QStringList{QStringLiteral("panel*star"), QStringLiteral("panel_a/b"),
                        QStringLiteral("panel_c\\d"), QStringLiteral("panel_x")}));
  QCOMPARE(names({{QStringLiteral("objectNamePattern"), QStringLiteral("panel[*]*")}}),
           QStringList{QStringLiteral("panel*star")});
  QCOMPARE(names({{QStringLiteral("objectNamePattern"), QStringLiteral("panel_[!a]*")}}),
           (QStringList{QStringLiteral("panel_c\\d"), QStringLiteral("panel_x")}));
  // The alias, and a pattern narrowed by class.
  QCOMPARE(names({{QStringLiteral("name_pattern"), QStringLiteral("panel_?")}}),
           QStringList{QStringLiteral("panel_x")});
  QCOMPARE(names({{QStringLiteral("objectNamePattern"), QStringLiteral("panel*")},
                  {QStringLiteral("className"), QStringLiteral("QPushButton")}}),
           QStringList{});
}

void TestNativeModeApi::testObjectNamePatternTakesAnyLiteralAndSet() {
  // A regex translation split an emoji's surrogate pair (the pattern was refused as invalid),
  // read `[:a:]` as a POSIX class, and took ~100 ms an object on a hostile pattern.
  // From its UTF-8 bytes: MSVC with Qt 5 takes a QStringLiteral through the code page (1252),
  // which has no emoji (C4566).
  const QString emoji = QString::fromUtf8("\xF0\x9F\x98\x80");
  for (const QString& name :
       {QStringLiteral("smile") + emoji + QLatin1Char('x'), QStringLiteral("x:y"),
        QStringLiteral(".dot"), QString(60, QLatin1Char('a'))}) {
    auto* w = new QLabel(QStringLiteral("p"), m_testWindow);
    w->setObjectName(name);
  }
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  const auto count = [this](const QString& pattern) {
    return callResult("qt.objects.search",
                      QJsonObject{{QStringLiteral("objectNamePattern"), pattern}})
        .toObject()[QStringLiteral("objects")]
        .toArray()
        .size();
  };

  QCOMPARE(count(QStringLiteral("smile") + emoji + QLatin1Char('*')), 1);
  QCOMPARE(count(QStringLiteral("smile?x")), 1);  // the emoji is one character
  QCOMPARE(count(QStringLiteral("x[:]y")), 1);
  QCOMPARE(count(QStringLiteral("[:a:]")), 0);  // a set of `:` and `a`, not a POSIX class
  QCOMPARE(count(QStringLiteral("[.]dot")), 1);

  QElapsedTimer timer;
  timer.start();
  QCOMPARE(count(QStringLiteral("*?*?*?*?*?*?*?*?*?*?[bc]")), 0);
  QVERIFY2(timer.elapsed() < 200, qPrintable(QStringLiteral("%1 ms").arg(timer.elapsed())));
}

void TestNativeModeApi::testObjectsSearchRefusesAnInvalidPattern() {
  QJsonObject error =
      callExpectError("qt.objects.search",
                      QJsonObject{{QStringLiteral("objectNamePattern"), QStringLiteral("[ab")}});
  QEXPECT_THAT(error,
               AllOf(HasJsonField("code", Eq(static_cast<int>(JsonRpcError::kInvalidParams))),
                     HasJsonField("message", QStrContains("Invalid objectNamePattern"))));
}

void TestNativeModeApi::testObjectsSearchRefusesNameAndPatternTogether() {
  QJsonObject error =
      callExpectError("qt.objects.search",
                      QJsonObject{{QStringLiteral("objectName"), QStringLiteral("a")},
                                  {QStringLiteral("objectNamePattern"), QStringLiteral("a*")}});
  QEXPECT_THAT(error,
               AllOf(HasJsonField("code", Eq(static_cast<int>(JsonRpcError::kInvalidParams))),
                     HasJsonField("message", QStrContains("not both"))));
}

void TestNativeModeApi::testObjectsSearchByProperties() {
  auto* w = new QPushButton(QStringLiteral("Go"), m_testWindow);
  w->setObjectName(QStringLiteral("propTestBtn"));
  w->setEnabled(false);
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);

  QJsonObject params;
  params[QStringLiteral("className")] = QStringLiteral("QPushButton");
  QJsonObject props;
  props[QStringLiteral("enabled")] = false;
  params[QStringLiteral("properties")] = props;
  QJsonValue result = callResult("qt.objects.search", params);

  QJsonArray objects = result.toObject()[QStringLiteral("objects")].toArray();
  QEXPECT_THAT(objects, JsonArrayContains(HasJsonField("objectName", QStrEq("propTestBtn"))));
}

void TestNativeModeApi::testObjectsSearchEmptyFilters() {
  QJsonObject params;
  QJsonValue result = callResult("qt.objects.search", params);
  QEXPECT_THAT(result.isObject(), IsTrue());
  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj,
               AllOf(HasJsonField("objects"), HasJsonField("count"), HasJsonField("truncated")));
  QEXPECT_THAT(obj[QStringLiteral("count")].toInt(), Gt(0));
}

void TestNativeModeApi::testObjectsSearchByRootOnly() {
  QString rootId = ObjectRegistry::instance()->objectId(m_testWindow);
  QJsonObject params;
  params[QStringLiteral("root")] = rootId;
  QJsonValue result = callResult("qt.objects.search", params);
  QEXPECT_THAT(result.isObject(), IsTrue());
  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj, HasJsonField("objects"));
  QJsonArray objects = obj[QStringLiteral("objects")].toArray();
  QEXPECT_THAT(objects.size(), Ge(1));

  QEXPECT_THAT(objects, JsonArrayContains(HasJsonField("objectName", QStrEq("testBtn"))));
}

void TestNativeModeApi::testObjectsSearchNonExistentRootThrows() {
  QJsonObject error = callExpectError(
      "qt.objects.search",
      QJsonObject{{QStringLiteral("root"), QStringLiteral("nonexistent/root/path")}});
  QEXPECT_THAT(
      error,
      AllOf(HasJsonField("code", Eq(static_cast<int>(ErrorCode::kObjectNotFound))),
            HasJsonField("message", QStrContains("Root object not found")),
            HasJsonField("data", AllOf(HasJsonField("method", QStrEq("qt.objects.search")),
                                       HasJsonField("root", QStrEq("nonexistent/root/path"))))));
}

void TestNativeModeApi::testObjectsSearchByRootOnlySubtreeIsolation() {
  // Scoping search to m_testButton should only find m_testButton itself and any descendants,
  // never sibling widgets like m_testLineEdit or m_testButton2.
  QString buttonId = ObjectRegistry::instance()->objectId(m_testButton);
  QJsonObject params;
  params[QStringLiteral("root")] = buttonId;
  QJsonValue result = callResult("qt.objects.search", params);
  QEXPECT_THAT(result.isObject(), IsTrue());

  QJsonArray objects = result.toObject()[QStringLiteral("objects")].toArray();
  QEXPECT_THAT(objects.size(), Ge(1));
  for (const auto& val : objects) {
    QString name = val.toObject()[QStringLiteral("objectName")].toString();
    QEXPECT_THAT(name, Ne(QStringLiteral("testLineEdit")));
    QEXPECT_THAT(name, Ne(QStringLiteral("otherBtn")));
  }
}

void TestNativeModeApi::testObjectsSearchParamAliases() {
  // test 'name' alias for 'objectName'
  QJsonObject params1;
  params1[QStringLiteral("name")] = QStringLiteral("testBtn");
  QJsonValue res1 = callResult("qt.objects.search", params1);
  QEXPECT_THAT(res1.toObject()[QStringLiteral("count")].toInt(), Ge(1));

  // test 'class_name' alias for 'className'
  QJsonObject params2;
  params2[QStringLiteral("class_name")] = QStringLiteral("QPushButton");
  QJsonValue res2 = callResult("qt.objects.search", params2);
  QEXPECT_THAT(res2.toObject()[QStringLiteral("count")].toInt(), Ge(1));

  // test 'rootId' alias for 'root'
  QString rootId = ObjectRegistry::instance()->objectId(m_testWindow);
  QJsonObject params3;
  params3[QStringLiteral("rootId")] = rootId;
  QJsonValue res3 = callResult("qt.objects.search", params3);
  QEXPECT_THAT(res3.toObject()[QStringLiteral("count")].toInt(), Ge(1));
}

void TestNativeModeApi::testObjectsSearchLimitTruncation() {
  auto* lbl = new QLabel(QStringLiteral("truncTest"), m_testWindow);
  lbl->setObjectName(QStringLiteral("truncLabel_0"));
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);

  QJsonObject params;
  params[QStringLiteral("objectName")] = QStringLiteral("truncLabel_0");
  params[QStringLiteral("limit")] = 0;
  QJsonValue result = callResult("qt.objects.search", params);
  QJsonObject obj = result.toObject();
  QEXPECT_THAT(obj, AllOf(HasJsonField("count", Eq(0)), HasJsonField("truncated", Eq(true))));
}

// An application getter can destroy an object the search has already collected
// but not yet looked at. The search must notice, skip it, and say so, instead of
// dereferencing freed memory.
void TestNativeModeApi::testObjectsSearchSkipsSiblingDestroyedByPropertyGetter() {
  QObject root;
  root.setObjectName(QStringLiteral("tripwireRoot"));
  auto* tripwire = new TripwireObject(&root);
  tripwire->setObjectName(QStringLiteral("tripwire"));
  auto* victim = new TripwireObject(&root);  // would match too, were it still alive
  victim->setObjectName(QStringLiteral("victim"));
  tripwire->victim = victim;

  const QJsonValue result = callResult(
      "qt.objects.search", QJsonObject{{"root", ObjectRegistry::instance()->objectId(&root)},
                                       {"properties", QJsonObject{{"armed", 1}}}});

  QEXPECT_THAT(
      result.toObject(),
      AllOf(
          HasJsonField("objects",
                       AllOf(JsonArrayContains(HasJsonField("objectName", QStrEq("tripwire"))),
                             Not(JsonArrayContains(HasJsonField("objectName", QStrEq("victim")))))),
          HasJsonField("skippedDestroyed", Eq(1))));
}

// The getter destroys the very object being matched. It matched on the way in,
// but there is nothing left to describe on the way out.
void TestNativeModeApi::testObjectsSearchSkipsObjectThatDestroysItselfWhenRead() {
  QObject root;
  auto* tripwire = new TripwireObject(&root);
  tripwire->setObjectName(QStringLiteral("selfDestruct"));
  tripwire->victim = tripwire;

  const QJsonValue result = callResult(
      "qt.objects.search", QJsonObject{{"root", ObjectRegistry::instance()->objectId(&root)},
                                       {"properties", QJsonObject{{"armed", 1}}}});

  QEXPECT_THAT(result.toObject(),
               AllOf(HasJsonField("count", Eq(0)), HasJsonField("skippedDestroyed", Eq(1))));
}

// The shape of a crash seen in the field: an application starting up creates and
// destroys objects on worker threads while a client polls an objectName search.
// Reading those objects from the GUI thread races their own thread -- even the
// objectName -- so the search must not read them at all.
void TestNativeModeApi::testObjectsSearchSurvivesObjectsDyingOnAnotherThread() {
  std::atomic<bool> stop{false};
  QThread* churn = QThread::create([&stop] {
    while (!stop.load(std::memory_order_relaxed)) {
      QObject parent;
      for (int i = 0; i < 64; ++i) {
        (new QObject(&parent))->setObjectName(QStringLiteral("churnTarget"));
      }
    }
  });
  churn->start();

  for (int i = 0; i < 400; ++i) {
    const QJsonValue result =
        callResult("qt.objects.search", QJsonObject{{"objectName", "churnTarget"}, {"limit", 5}});
    QEXPECT_THAT(result.toObject(), HasJsonField("count", Eq(0)));
  }

  stop.store(true);
  churn->wait();
  delete churn;
}

// ID generation reads the `text` property of an object without an objectName,
// and that getter is application code too.
void TestNativeModeApi::testObjectsSearchSkipsObjectDestroyedWhileItsIdIsBuilt() {
  QObject root;
  new TextTripwire(&root);

  const QJsonValue result = callResult(
      "qt.objects.search", QJsonObject{{"root", ObjectRegistry::instance()->objectId(&root)},
                                       {"className", "TextTripwire"}});

  QEXPECT_THAT(result.toObject(),
               AllOf(HasJsonField("count", Eq(0)), HasJsonField("skippedDestroyed", Eq(1))));
}

// Building one match's ID reads its same-class siblings' `text`, and one of
// those getters destroys the match itself. The ID is abandoned, the match
// skipped, and every other match still described.
void TestNativeModeApi::testObjectsSearchSurvivesASiblingDestroyedWhileAnIdIsBuilt() {
  QObject root;
  root.setObjectName(QStringLiteral("siblingKillRoot"));
  auto* target = new SiblingKiller(&root);
  auto* killer = new SiblingKiller(&root);
  killer->victim = target;

  const QJsonValue result = callResult(
      "qt.objects.search", QJsonObject{{"root", ObjectRegistry::instance()->objectId(&root)},
                                       {"className", "SiblingKiller"}});

  QEXPECT_THAT(result.toObject(),
               AllOf(HasJsonField("count", Eq(1)), HasJsonField("skippedDestroyed", Eq(1)),
                     HasJsonField("objects", JsonArrayContains(HasJsonField(
                                                 "objectId", QStrContains("text_killer"))))));
}

// truncated means a match was left out -- not that candidates were left unexamined.
void TestNativeModeApi::testObjectsSearchTruncatedIsExactWithPropertyFilters() {
  QObject root;
  root.setObjectName(QStringLiteral("truncRoot"));
  for (const bool armed : {true, false, true, false, false}) {
    auto* child = armed ? new TripwireObject(&root) : new QObject(&root);
    child->setObjectName(QStringLiteral("truncChild"));
  }

  const QJsonValue result = callResult(
      "qt.objects.search", QJsonObject{{"root", ObjectRegistry::instance()->objectId(&root)},
                                       {"properties", QJsonObject{{"armed", 1}}},
                                       {"limit", 2}});

  QEXPECT_THAT(result.toObject(),
               AllOf(HasJsonField("count", Eq(2)), HasJsonField("truncated", Eq(false))));
}

void TestNativeModeApi::testObjectsSearchRunsGettersWithoutHoldingTheRegistry() {
  QObject root;
  (new WaitsOnWorker(&root))->setObjectName(QStringLiteral("waitsOnWorker"));

  const QJsonValue result = callResult(
      "qt.objects.search", QJsonObject{{"root", ObjectRegistry::instance()->objectId(&root)},
                                       {"properties", QJsonObject{{"workerFinished", true}}}});

  QEXPECT_THAT(result.toObject(),
               HasJsonField("objects", JsonArrayContains(
                                           HasJsonField("objectName", QStrEq("waitsOnWorker")))));
}

// An object another thread owns is never read from the GUI thread; the search
// says how many it passed over instead.
void TestNativeModeApi::testObjectsSearchLeavesOtherThreadsObjectsAlone() {
  ParkedOnWorker<> parked(QStringLiteral("parkedOnWorker"));

  const QJsonValue result =
      callResult("qt.objects.search", QJsonObject{{"objectName", "parkedOnWorker"}});

  QEXPECT_THAT(result.toObject(),
               AllOf(HasJsonField("count", Eq(0)), HasJsonField("skippedForeignThread", Ge(1))));
}

void TestNativeModeApi::testObjectsSearchRefusesARootOnAnotherThread() {
  ParkedOnWorker<> parked(QStringLiteral("foreignRoot"));

  const QJsonObject error = callExpectError(
      "qt.objects.search",
      QJsonObject{{"root", QString::number(ObjectResolver::assignNumericId(parked.object()))}});

  QEXPECT_THAT(error, HasJsonField("message", QStrContains("another thread")));
}

// objectId() keeps a cached ID fresh by connecting to objectNameChanged. Made
// from the GUI thread to an object another thread owns, that connect() races
// the owner's destructor.
void TestNativeModeApi::testObjectIdDoesNotConnectToAnotherThreadsObject() {
  ParkedOnWorker<ReceiverCounter> parked(QStringLiteral("parkedForId"));

  ObjectRegistry::instance()->objectId(parked.object());

  QEXPECT_THAT(parked.object()->receivers(SIGNAL(objectNameChanged(QString))), Eq(0));
}

// ========================================================================
// Property Tests
// ========================================================================

void TestNativeModeApi::testPropertiesGetSet() {
  QString objectId = ObjectRegistry::instance()->objectId(m_testButton);

  // Get text
  QJsonValue getResult =
      callResult("qt.properties.get", QJsonObject{{"objectId", objectId}, {"name", "text"}});
  QEXPECT_THAT(getResult.isObject(), IsTrue());
  QEXPECT_THAT(getResult.toObject(), HasJsonField("value", QStrEq("Test Button")));

  // Set text
  QJsonValue setResult =
      callResult("qt.properties.set",
                 QJsonObject{{"objectId", objectId}, {"name", "text"}, {"value", "Changed"}});
  QEXPECT_THAT(setResult.isObject(), IsTrue());
  QEXPECT_THAT(setResult.toObject(), HasJsonField("ok", Eq(true)));

  // Verify change via get
  QJsonValue getResult2 =
      callResult("qt.properties.get", QJsonObject{{"objectId", objectId}, {"name", "text"}});
  QEXPECT_THAT(getResult2.toObject(), HasJsonField("value", QStrEq("Changed")));

  // Also verify via direct Qt API
  QEXPECT_THAT(m_testButton->text(), QStrEq("Changed"));
}

// ========================================================================
// Method Tests
// ========================================================================

void TestNativeModeApi::testMethodsInvoke() {
  QString objectId = ObjectRegistry::instance()->objectId(m_testButton);

  // Invoke setEnabled(false) to disable the button
  QJsonValue result = callResult(
      "qt.methods.invoke",
      QJsonObject{{"objectId", objectId}, {"method", "setEnabled"}, {"args", QJsonArray{false}}});
  QEXPECT_THAT(result.isObject(), IsTrue());

  // Verify the button is now disabled
  QEXPECT_THAT(m_testButton->isEnabled(), IsFalse());

  // Re-enable for other tests
  m_testButton->setEnabled(true);
}

// A slot that opens a modal dialog spins an event loop inside the request that
// invoked it, and that loop re-enters the WebSocket dispatch. Deferred mode
// queues the call so the reply goes out first -- at the price of the result.
void TestNativeModeApi::testMethodsInvokeDeferredReturnsBeforeTheSlotRuns() {
  QSignalSpy clicked(m_testButton, &QPushButton::clicked);

  const QJsonValue result =
      callResult("qt.methods.invoke",
                 QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testButton)},
                             {"method", "click"},
                             {"deferred", true}});

  QEXPECT_THAT(result.toObject(),
               AllOf(HasJsonField("deferred", Eq(true)), DoesNotHaveJsonField("result")));
  QEXPECT_THAT(clicked.count(), Eq(0));
  QTRY_COMPARE(clicked.count(), 1);
}

// Deferring the call must not defer the diagnosis: a method that does not exist
// is still reported to the caller, not dropped on the floor later. A
// characterization test -- it passed before deferral existed -- that keeps a
// "defer the lookup too" implementation from slipping in.
void TestNativeModeApi::testMethodsInvokeDeferredStillRejectsAnUnknownMethod() {
  const QJsonObject error =
      callExpectError("qt.methods.invoke",
                      QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testButton)},
                                  {"method", "noSuchSlot"},
                                  {"deferred", true}});

  QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(ErrorCode::kMethodNotFound))));
}

// Arguments are converted when the request arrives, so an object argument is a
// pointer captured then. If it is destroyed before the call runs, the call must
// not run with it.
void TestNativeModeApi::testMethodsInvokeDeferredDropsTheCallWhenAnArgumentDies() {
  PointerSink sink(m_testWindow);
  sink.setObjectName(QStringLiteral("pointerSink"));
  auto* argument = new QObject(m_testWindow);
  argument->setObjectName(QStringLiteral("shortLivedArgument"));

  const QJsonValue result =
      callResult("qt.methods.invoke",
                 QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(&sink)},
                             {"method", "take"},
                             {"args", QJsonArray{ObjectRegistry::instance()->objectId(argument)}},
                             {"deferred", true}});
  QEXPECT_THAT(result.toObject(), HasJsonField("deferred", Eq(true)));

  QTest::ignoreMessage(QtWarningMsg,
                       QRegularExpression("object argument was destroyed before take ran"));
  delete argument;
  QCoreApplication::processEvents();
  QCoreApplication::processEvents();

  QEXPECT_THAT(sink.calls, Eq(0));
}

// A deferred call is queued to its target's thread. For another thread's object
// that is a thread whose event loop may never run it -- while the caller was
// told it was queued -- and whose objects cannot be checked safely from here.
void TestNativeModeApi::testMethodsInvokeDeferredRefusesAnotherThreadsObject() {
  ParkedOnWorker<> parked(QStringLiteral("deferredForeignTarget"));

  const QJsonObject error = callExpectError(
      "qt.methods.invoke",
      QJsonObject{{"objectId", QString::number(ObjectResolver::assignNumericId(parked.object()))},
                  {"method", "deleteLater"},
                  {"deferred", true}});

  QEXPECT_THAT(error, HasJsonField("message", QStrContains("another thread")));
}

// ========================================================================
// Signal Tests
// ========================================================================

void TestNativeModeApi::testSignalsSubscribeUnsubscribe() {
  QString objectId = ObjectRegistry::instance()->objectId(m_testButton);

  // Subscribe
  QJsonValue subResult = callResult("qt.signals.subscribe",
                                    QJsonObject{{"objectId", objectId}, {"signal", "clicked"}});
  QEXPECT_THAT(subResult.isObject(), IsTrue());

  QJsonObject subObj = subResult.toObject();
  QEXPECT_THAT(subObj, HasJsonField("subscriptionId", QStrStartsWith("sub_")));
  QString subscriptionId = subObj["subscriptionId"].toString();

  int countBefore = SignalMonitor::instance()->subscriptionCount();

  // Unsubscribe
  QJsonValue unsubResult =
      callResult("qt.signals.unsubscribe", QJsonObject{{"subscriptionId", subscriptionId}});
  QEXPECT_THAT(unsubResult.isObject(), IsTrue());
  QEXPECT_THAT(unsubResult.toObject(), HasJsonField("ok", Eq(true)));

  int countAfter = SignalMonitor::instance()->subscriptionCount();
  QEXPECT_THAT(countAfter, Eq(countBefore - 1));
}

// ========================================================================
// UI Tests
// ========================================================================

void TestNativeModeApi::testUiGeometry() {
  QString objectId = ObjectRegistry::instance()->objectId(m_testButton);

  QJsonValue result = callResult("qt.ui.geometry", QJsonObject{{"objectId", objectId}});
  QEXPECT_THAT(result.isObject(), IsTrue());

  QJsonObject geo = result.toObject();
  QEXPECT_THAT(
      geo, AllOf(HasJsonField("local"), HasJsonField("global"), HasJsonField("devicePixelRatio")));

  QJsonObject local = geo["local"].toObject();
  QEXPECT_THAT(local["width"].toInt(), Gt(0));
  QEXPECT_THAT(local["height"].toInt(), Gt(0));
}

void TestNativeModeApi::testUiScreenshot() {
  QString objectId = ObjectRegistry::instance()->objectId(m_testButton);

  QJsonValue result = callResult("qt.ui.screenshot", QJsonObject{{"objectId", objectId}});
  QEXPECT_THAT(result.isObject(), IsTrue());

  QJsonObject resObj = result.toObject();
  QEXPECT_THAT(resObj, HasJsonField("image"));

  QString image = resObj["image"].toString();
  QEXPECT_THAT(image, QIsNotEmpty());

  // Verify it decodes to valid PNG
  QByteArray decoded = QByteArray::fromBase64(image.toLatin1());
  QEXPECT_THAT(decoded.startsWith("\x89PNG"), IsTrue());
}

void TestNativeModeApi::testUiClick() {
  QString objectId = ObjectRegistry::instance()->objectId(m_testButton);

  QSignalSpy spy(m_testButton, &QPushButton::clicked);

  QJsonValue result = callResult("qt.ui.click", QJsonObject{{"objectId", objectId}});
  QApplication::processEvents();

  QEXPECT_THAT(result.isObject(), IsTrue());
  QEXPECT_THAT(result.toObject(), HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(spy.size(), Eq(1));
}

void TestNativeModeApi::testUiDoubleClick() {
  auto* probe = new DoubleClickProbeWidget(m_testWindow);
  probe->setObjectName(QStringLiteral("doubleClickProbe"));
  probe->setFixedSize(80, 30);
  m_testWindow->layout()->addWidget(probe);
  QApplication::processEvents();
  ObjectRegistry::instance()->scanExistingObjects(probe);

  QString objectId = ObjectRegistry::instance()->objectId(probe);
  QSignalSpy spy(probe, &DoubleClickProbeWidget::doubleClicked);

  QJsonValue result = callResult("qt.ui.doubleClick", QJsonObject{{"objectId", objectId}});
  QApplication::processEvents();
  QApplication::processEvents();

  QEXPECT_THAT(result.isObject(), IsTrue());
  QEXPECT_THAT(result.toObject(), HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(spy.size(), Eq(1));
}

void TestNativeModeApi::testUiSendKeys() {
  QString objectId = ObjectRegistry::instance()->objectId(m_testLineEdit);

  m_testLineEdit->clear();
  m_testLineEdit->setFocus();
  QApplication::processEvents();

  QJsonValue result =
      callResult("qt.ui.sendKeys", QJsonObject{{"objectId", objectId}, {"text", "Hello"}});
  QApplication::processEvents();

  QEXPECT_THAT(result.isObject(), IsTrue());
  QEXPECT_THAT(result.toObject(), HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(m_testLineEdit->text(), QStrEq("Hello"));
}

// route "windowSystem" delivers a key as the platform plugin does (qt_handleKeyEvent): the
// ShortcutOverride round, the shortcut map, then the focus widget.
void TestNativeModeApi::testUiSendKeysWindowSystemRunsTheShortcutMap() {
  int fired = 0;
  auto* shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+K")), m_testWindow);
  connect(shortcut, &QShortcut::activated, this, [&fired] { ++fired; });
  m_testWindow->activateWindow();
  QVERIFY(QTest::qWaitForWindowActive(m_testWindow));
  const QString objectId = ObjectRegistry::instance()->objectId(m_testButton);

  QJsonValue result = callResult(
      "qt.ui.sendKeys",
      QJsonObject{{"objectId", objectId}, {"sequence", "Ctrl+K"}, {"route", "windowSystem"}});
  QApplication::processEvents();
  QEXPECT_THAT(result.toObject(), HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(result.toObject(), HasJsonField("route", QStrEq("windowSystem")));
  QEXPECT_THAT(fired, Eq(1));
}

void TestNativeModeApi::testUiSendKeysWindowSystemLetsTheFocusWidgetOverride() {
  // A line edit claims Delete in ShortcutOverride, so a window shortcut on Delete must not fire.
  int fired = 0;
  auto* shortcut = new QShortcut(QKeySequence(Qt::Key_Delete), m_testWindow);
  connect(shortcut, &QShortcut::activated, this, [&fired] { ++fired; });
  m_testWindow->activateWindow();
  QVERIFY(QTest::qWaitForWindowActive(m_testWindow));
  m_testLineEdit->setText(QStringLiteral("ab"));
  m_testLineEdit->setCursorPosition(0);

  callResult("qt.ui.sendKeys",
             QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testLineEdit)},
                         {"sequence", "Delete"},
                         {"route", "windowSystem"}});
  QApplication::processEvents();
  QEXPECT_THAT(fired, Eq(0));
  QEXPECT_THAT(m_testLineEdit->text(), QStrEq("b"));
}

// A window shortcut answers only in the active window. An app the system won't bring to the front
// has none, so the route makes the target's window the focus window before the key.
void TestNativeModeApi::testUiSendKeysWindowSystemReachesAWindowThatIsNotActive() {
  int fired = 0;
  auto* shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+K")), m_testWindow);
  connect(shortcut, &QShortcut::activated, this, [&fired] { ++fired; });
  QWidget other;
  other.show();
  other.activateWindow();
  QVERIFY(QTest::qWaitForWindowActive(&other));
  QEXPECT_THAT(m_testWindow->isActiveWindow(), IsFalse());

  callResult("qt.ui.sendKeys",
             QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testLineEdit)},
                         {"sequence", "Ctrl+K"},
                         {"route", "windowSystem"}});
  QApplication::processEvents();
  QEXPECT_THAT(fired, Eq(1));
  QEXPECT_THAT(m_testWindow->isActiveWindow(), IsTrue());
  QEXPECT_THAT(m_testLineEdit->hasFocus(), IsTrue());
}

void TestNativeModeApi::testUiSendKeysWindowSystemToAWindowKeepsItsFocus() {
  // Naming the window sends the key to whatever the app has focused there, as a keyboard does:
  // a check that set focus itself must not have it moved by the press.
  m_testWindow->activateWindow();
  QVERIFY(QTest::qWaitForWindowActive(m_testWindow));
  m_testLineEdit->clear();
  m_testLineEdit->setFocus();
  QApplication::processEvents();

  callResult("qt.ui.sendKeys",
             QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testWindow)},
                         {"text", "hi"},
                         {"route", "windowSystem"}});
  QApplication::processEvents();
  QEXPECT_THAT(m_testLineEdit->text(), QStrEq("hi"));
  QEXPECT_THAT(m_testLineEdit->hasFocus(), IsTrue());
}

void TestNativeModeApi::testUiSendKeysWindowSystemWithNoTargetGoesToTheFocusWindow() {
  // As a keyboard's key: no target named, it goes to the app's focus window and what has focus
  // there.
  m_testWindow->activateWindow();
  QVERIFY(QTest::qWaitForWindowActive(m_testWindow));
  m_testLineEdit->clear();
  m_testLineEdit->setFocus();
  QApplication::processEvents();

  QJsonValue result =
      callResult("qt.ui.sendKeys", QJsonObject{{"text", "ok"}, {"route", "windowSystem"}});
  QApplication::processEvents();
  QEXPECT_THAT(result.toObject(), HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(m_testLineEdit->text(), QStrEq("ok"));
}

// A modal dialog has the keyboard whatever Qt believes the focus window is: an app that isn't in
// front is never told its dialog became the key window, and still calls the window behind it the
// focus window.
void TestNativeModeApi::
    testUiSendKeysWindowSystemWithNoTargetGoesToAModalDialogOverTheFocusWindow() {
  QDialog dialog(m_testWindow);
  dialog.setModal(true);
  dialog.show();
  QVERIFY(QTest::qWaitForWindowExposed(&dialog));
  // The state such an app is in: the window behind the dialog is the focus window.
  callResult("qt.ui.sendKeys",
             QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testWindow)},
                         {"sequence", "Shift"},
                         {"route", "windowSystem"}});
  QCOMPARE(QGuiApplication::focusWindow(), m_testWindow->windowHandle());

  callResult("qt.ui.sendKeys", QJsonObject{{"sequence", "Escape"}, {"route", "windowSystem"}});
  QTRY_VERIFY(!dialog.isVisible());
}

void TestNativeModeApi::testUiSendKeysWindowSystemTextWithModifiersRunsTheShortcutMap() {
  // text with modifiers is a chord per character, so it reaches the shortcut map as a sequence
  // does.
  int fired = 0;
  auto* shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+K")), m_testWindow);
  connect(shortcut, &QShortcut::activated, this, [&fired] { ++fired; });
  m_testWindow->activateWindow();
  QVERIFY(QTest::qWaitForWindowActive(m_testWindow));
  m_testLineEdit->clear();

  callResult("qt.ui.sendKeys",
             QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testLineEdit)},
                         {"text", "k"},
                         {"modifiers", "ctrl"},
                         {"route", "windowSystem"}});
  QApplication::processEvents();
  QEXPECT_THAT(fired, Eq(1));
  QEXPECT_THAT(m_testLineEdit->text(), QStrEq(""));
}

void TestNativeModeApi::testUiSendKeysWindowSystemRefusesSequenceWithModifiers() {
  // The same rule as the direct route: a sequence spells its own modifiers.
  const QJsonObject error = callExpectError(
      "qt.ui.sendKeys",
      QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testLineEdit)},
                  {"sequence", "K"},
                  {"modifiers", "ctrl"},
                  {"route", "windowSystem"}});
  QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(JsonRpcError::kInvalidParams))));
}

void TestNativeModeApi::testUiSendKeysRefusesAnUnknownRouteBeforeLookingForATarget() {
  // With no objectId either, the answer names the route, not a missing target.
  const QJsonObject error =
      callExpectError("qt.ui.sendKeys", QJsonObject{{"sequence", "Delete"}, {"route", "keyboard"}});
  QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(JsonRpcError::kInvalidParams))));
  QEXPECT_THAT(error[QStringLiteral("message")].toString(), QStrContains("Unknown route"));
}

void TestNativeModeApi::testUiSendKeysWindowSystemRefusesANonVisualObject() {
  QObject plain;
  plain.setObjectName(QStringLiteral("plainObject"));
  const QJsonObject error = callExpectError(
      "qt.ui.sendKeys", QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(&plain)},
                                    {"sequence", "Delete"},
                                    {"route", "windowSystem"}});
  QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(ErrorCode::kObjectNotWidget))));
}

void TestNativeModeApi::testUiSendKeysWindowSystemRefusesAWidgetThatWasNeverShown() {
  // No native window yet, so nowhere for the window system to deliver a key.
  QWidget neverShown;
  neverShown.setObjectName(QStringLiteral("neverShown"));
  const QJsonObject error = callExpectError(
      "qt.ui.sendKeys", QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(&neverShown)},
                                    {"sequence", "Delete"},
                                    {"route", "windowSystem"}});
  QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(ErrorCode::kWidgetNotVisible))));
}

void TestNativeModeApi::testUiSendKeysWindowSystemSurvivesAKeyThatDestroysItsWindow() {
  // As Escape on a dialog: the press removes the window, so there is nothing to release into.
  QPointer<QWindow> window = new ClosesOnKeyWindow();
  window->setObjectName(QStringLiteral("closesOnKey"));
  window->show();

  QJsonValue result = callResult(
      "qt.ui.sendKeys", QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(window)},
                                    {"sequence", "Escape"},
                                    {"route", "windowSystem"}});
  QEXPECT_THAT(result.toObject(), HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(window.isNull(), IsTrue());
  delete window;
}

void TestNativeModeApi::testUiSendKeysWindowSystemStopsWhenTheTextDestroysItsWindow() {
  // The text's key closes the window (deleteLater, run by the text's event processing), so the
  // sequence must not be delivered to it afterwards.
  QPointer<QWindow> window = new ClosesOnKeyWindow();
  window->setObjectName(QStringLiteral("closesOnText"));
  window->show();

  QJsonValue result = callResult(
      "qt.ui.sendKeys", QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(window)},
                                    {"text", "x"},
                                    {"sequence", "Escape"},
                                    {"route", "windowSystem"}});
  QEXPECT_THAT(window.isNull(), IsTrue());
  QEXPECT_THAT(result.toObject(), HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(result.toObject(), HasJsonField("targetDestroyed", Eq(true)));
  QEXPECT_THAT(result.toObject(), HasJsonField("destroyedDuring", QStrEq("sendText")));
  delete window;
}

void TestNativeModeApi::testUiSendKeysDirectRouteByNameIsTheDefault() {
  m_testLineEdit->clear();
  QJsonValue result =
      callResult("qt.ui.sendKeys",
                 QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testLineEdit)},
                             {"text", "Hi"},
                             {"route", "direct"}});
  QApplication::processEvents();
  QEXPECT_THAT(result.toObject(), HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(result.toObject().contains(QStringLiteral("route")), IsFalse());
  QEXPECT_THAT(m_testLineEdit->text(), QStrEq("Hi"));
}

void TestNativeModeApi::testUiSendKeysRefusesAnUnknownRoute() {
  const QJsonObject error = callExpectError(
      "qt.ui.sendKeys",
      QJsonObject{{"objectId", ObjectRegistry::instance()->objectId(m_testLineEdit)},
                  {"sequence", "Delete"},
                  {"route", "keyboard"}});
  QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(JsonRpcError::kInvalidParams))));
}

void TestNativeModeApi::testApiUiSendKeysTextDestroysWidgetBeforeSequence() {
  // An in-place editor that commits on Return and disposes of itself, queued,
  // so the teardown runs in the event processing after the text is typed.
  auto* editor = new QLineEdit();
  editor->show();
  QApplication::processEvents();
  ObjectRegistry::instance()->scanExistingObjects(editor);
  const QPointer<QLineEdit> safeEditor(editor);
  connect(
      editor, &QLineEdit::returnPressed, this, [safeEditor]() { delete safeEditor.data(); },
      Qt::QueuedConnection);
  const QString objectId = ObjectRegistry::instance()->objectId(editor);

  const QJsonObject result =
      callResult("qt.ui.sendKeys",
                 QJsonObject{{"objectId", objectId}, {"text", "x\n"}, {"sequence", "Ctrl+A"}})
          .toObject();

  QEXPECT_THAT(safeEditor.isNull(), IsTrue());
  QEXPECT_THAT(result, HasJsonField("ok", Eq(true)));
  QEXPECT_THAT(result, HasJsonField("targetDestroyed", Eq(true)));
  QEXPECT_THAT(result, HasJsonField("destroyedDuring", QStrEq("sendText")));
}

// ========================================================================
// Name Map Tests
// ========================================================================

void TestNativeModeApi::testNamesRegisterAndList() {
  // Register a name
  QJsonValue regResult = callResult("qt.names.register",
                                    QJsonObject{{"name", "myBtn"}, {"path", "testWindow/testBtn"}});
  QEXPECT_THAT(regResult.isObject(), IsTrue());
  QEXPECT_THAT(regResult.toObject(), HasJsonField("ok", Eq(true)));

  // List names
  QJsonValue listResult = callResult("qt.names.list", QJsonObject());
  QEXPECT_THAT(listResult.isObject(), IsTrue());

  QJsonObject names = listResult.toObject();
  QEXPECT_THAT(names, HasJsonField("myBtn", QStrEq("testWindow/testBtn")));
}

void TestNativeModeApi::testNamesUnregister() {
  // Register a name
  callResult("qt.names.register", QJsonObject{{"name", "tempName"}, {"path", "some/path"}});

  // Verify it exists
  QJsonValue listBefore = callResult("qt.names.list", QJsonObject());
  QEXPECT_THAT(listBefore.toObject(), HasJsonField("tempName"));

  // Unregister
  QJsonValue unregResult = callResult("qt.names.unregister", QJsonObject{{"name", "tempName"}});
  QEXPECT_THAT(unregResult.isObject(), IsTrue());
  QEXPECT_THAT(unregResult.toObject(), HasJsonField("ok", Eq(true)));

  // Verify gone
  QJsonValue listAfter = callResult("qt.names.list", QJsonObject());
  QEXPECT_THAT(listAfter.toObject(), DoesNotHaveJsonField("tempName"));
}

void TestNativeModeApi::testNamesValidate() {
  // Register a name pointing to a valid path
  QString validPath = ObjectRegistry::instance()->objectId(m_testButton);
  callResult("qt.names.register", QJsonObject{{"name", "validBtn"}, {"path", validPath}});

  // Register a name pointing to an invalid path
  callResult("qt.names.register",
             QJsonObject{{"name", "invalidBtn"}, {"path", "nonexistent/path"}});

  // Validate
  QJsonValue result = callResult("qt.names.validate", QJsonObject());
  QEXPECT_THAT(result.isArray(), IsTrue());

  QJsonArray validations = result.toArray();
  QEXPECT_THAT(validations.size(), Ge(2));

  // Check that validBtn is valid and invalidBtn is invalid
  QEXPECT_THAT(validations,
               AllOf(JsonArrayContains(AllOf(HasJsonField("name", QStrEq("validBtn")),
                                             HasJsonField("valid", Eq(true)))),
                     JsonArrayContains(AllOf(HasJsonField("name", QStrEq("invalidBtn")),
                                             HasJsonField("valid", Eq(false))))));
}

// ========================================================================
// ObjectResolver Multi-style Tests
// ========================================================================

void TestNativeModeApi::testNumericIdResolution() {
  // Assign a numeric ID to the button via the resolver
  int numericId = ObjectResolver::assignNumericId(m_testButton);
  QEXPECT_THAT(numericId, Gt(0));

  // Now call qt.objects.inspect using the numeric ID format "#N"
  QString numericRef = QString("#%1").arg(numericId);
  QJsonValue infoResult = callResult("qt.objects.inspect", QJsonObject{{"objectId", numericRef}});
  QEXPECT_THAT(infoResult.isObject(), IsTrue());
  QJsonObject info = infoResult.toObject()["info"].toObject();
  QEXPECT_THAT(info, HasJsonField("className", QStrEq("QPushButton")));

  // Verify automatic cleanup on object destruction
  int tempId = -1;
  {
    QObject tempObj;
    tempId = ObjectResolver::assignNumericId(&tempObj);
    QEXPECT_THAT(tempId, Gt(0));
    QCOMPARE(ObjectResolver::findByNumericId(tempId), &tempObj);
  }
  // After destruction, lookup returns nullptr and id mapping is gone
  QCOMPARE(ObjectResolver::findByNumericId(tempId), nullptr);

  // Test findByNumericIdExpected
  int expId = ObjectResolver::assignNumericId(m_testButton);
  auto numExpRes = ObjectResolver::findByNumericIdExpected(expId);
  QVERIFY(numExpRes.has_value());
  QCOMPARE(*numExpRes, static_cast<QObject*>(m_testButton));

  auto numBadRes = ObjectResolver::findByNumericIdExpected(999999);
  QVERIFY(!numBadRes.has_value());
  QEXPECT_THAT(numBadRes.error(), QStrContains("not found"));

  auto numNegRes = ObjectResolver::findByNumericIdExpected(-5);
  QVERIFY(!numNegRes.has_value());
  QEXPECT_THAT(numNegRes.error(), QStrContains("positive"));
}

void TestNativeModeApi::testSymbolicNameResolution() {
  // Get the hierarchical path of the test button
  QString hierPath = ObjectRegistry::instance()->objectId(m_testButton);
  QEXPECT_THAT(hierPath, QIsNotEmpty());

  // Register a symbolic name for it
  callResult("qt.names.register", QJsonObject{{"name", "symBtn"}, {"path", hierPath}});

  // Now call qt.objects.inspect using the symbolic name
  QJsonValue infoResult = callResult("qt.objects.inspect", QJsonObject{{"objectId", "symBtn"}});
  QEXPECT_THAT(infoResult.isObject(), IsTrue());
  QJsonObject info = infoResult.toObject()["info"].toObject();
  QEXPECT_THAT(info, HasJsonField("className", QStrEq("QPushButton")));
}

void TestNativeModeApi::testResolveExpectedMonadic() {
  // 1. Successful resolution returns expected holding pointer
  QString hierPath = ObjectRegistry::instance()->objectId(m_testButton);
  auto res = ObjectResolver::resolveExpected(hierPath);
  QVERIFY(res.has_value());
  QCOMPARE(*res, static_cast<QObject*>(m_testButton));

  // 2. Monadic chaining via .and_then()
  auto widgetRes =
      res.and_then([](QObject* obj) -> qtPilot::expected<QWidget*, ObjectResolver::ResolveError> {
        if (auto* w = qobject_cast<QWidget*>(obj)) {
          return w;
        }
        return qtPilot::unexpected(ObjectResolver::ResolveError{
            ObjectResolver::ResolveErrorKind::NotFound, QString(), "Not a widget"});
      });
  QVERIFY(widgetRes.has_value());
  QCOMPARE(*widgetRes, static_cast<QWidget*>(m_testButton));

  // 3. Monadic transformation via .transform()
  auto classRes = widgetRes.transform(
      [](QWidget* w) { return QString::fromUtf8(w->metaObject()->className()); });
  QVERIFY(classRes.has_value());
  QCOMPARE(*classRes, QStringLiteral("QPushButton"));

  // 3b. Numeric resolution via resolveExpected
  int numId = ObjectResolver::assignNumericId(m_testButton);
  auto numRes = ObjectResolver::resolveExpected(QString::number(numId));
  QVERIFY(numRes.has_value());
  QCOMPARE(*numRes, static_cast<QObject*>(m_testButton));

  auto hashNumRes = ObjectResolver::resolveExpected(QStringLiteral("#%1").arg(numId));
  QVERIFY(hashNumRes.has_value());
  QCOMPARE(*hashNumRes, static_cast<QObject*>(m_testButton));

  // 3c. Symbolic resolution via resolveExpected
  SymbolicNameMap::instance()->registerName(QStringLiteral("myButton"), hierPath);
  auto symRes = ObjectResolver::resolveExpected(QStringLiteral("myButton"));
  QVERIFY(symRes.has_value());
  QCOMPARE(*symRes, static_cast<QObject*>(m_testButton));
  SymbolicNameMap::instance()->unregisterName(QStringLiteral("myButton"));

  // 4. Empty identifier produces EmptyId error
  auto emptyRes = ObjectResolver::resolveExpected("");
  QVERIFY(!emptyRes.has_value());
  QCOMPARE(static_cast<int>(emptyRes.error().kind),
           static_cast<int>(ObjectResolver::ResolveErrorKind::EmptyId));

  // 5. Nonexistent identifier produces NotFound error
  auto missingRes = ObjectResolver::resolveExpected("nonexistent_id_404");
  QVERIFY(!missingRes.has_value());
  QCOMPARE(static_cast<int>(missingRes.error().kind),
           static_cast<int>(ObjectResolver::ResolveErrorKind::NotFound));

  // 6. Monadic parameter extractors via JSON-RPC
  // Missing required "name" parameter produces kInvalidParams
  QJsonObject missingNameErr =
      callExpectError("qt.properties.get", QJsonObject{{"objectId", hierPath}});
  QCOMPARE(missingNameErr["code"].toInt(), static_cast<int>(JsonRpcError::kInvalidParams));

  // Missing required "value" parameter produces kInvalidParams
  QJsonObject missingValErr =
      callExpectError("qt.properties.set", QJsonObject{{"objectId", hierPath}, {"name", "text"}});
  QCOMPARE(missingValErr["code"].toInt(), static_cast<int>(JsonRpcError::kInvalidParams));

  // Missing required "method" parameter produces kInvalidParams
  QJsonObject missingMethodErr =
      callExpectError("qt.methods.invoke", QJsonObject{{"objectId", hierPath}});
  QCOMPARE(missingMethodErr["code"].toInt(), static_cast<int>(JsonRpcError::kInvalidParams));
}

void TestNativeModeApi::testSymbolicNameMapExpectedMonadic() {
  auto* nameMap = SymbolicNameMap::instance();
  QString hierPath = ObjectRegistry::instance()->objectId(m_testButton);

  // 1. resolveExpected
  nameMap->registerName(QStringLiteral("okBtn"), hierPath);
  auto foundRes = nameMap->resolveExpected(QStringLiteral("okBtn"));
  QVERIFY(foundRes.has_value());
  QCOMPARE(*foundRes, hierPath);

  auto missingRes = nameMap->resolveExpected(QStringLiteral("nonexistentSymbol"));
  QVERIFY(!missingRes.has_value());
  QEXPECT_THAT(missingRes.error(), QStrContains("not registered"));

  // 2. loadFromFileExpected error paths
  auto badLoad = nameMap->loadFromFileExpected(QStringLiteral("/path/does/not/exist/names.json"));
  QVERIFY(!badLoad.has_value());
  QEXPECT_THAT(badLoad.error(), QStrContains("Failed to open file"));

  // 3. saveToFileExpected error path
  auto badSave = nameMap->saveToFileExpected(QStringLiteral("/invalid/root/path/names.json"));
  QVERIFY(!badSave.has_value());
  QEXPECT_THAT(badSave.error(), QStrContains("Failed to write file"));

  // 4. saveToFileExpected and loadFromFileExpected round-trip
  QTemporaryFile tmpFile;
  QVERIFY(tmpFile.open());
  QString tmpPath = tmpFile.fileName();
  tmpFile.close();

  auto saveOk = nameMap->saveToFileExpected(tmpPath);
  QVERIFY(saveOk.has_value());

  nameMap->unregisterName(QStringLiteral("okBtn"));
  QVERIFY(!nameMap->resolveExpected(QStringLiteral("okBtn")).has_value());

  auto loadOk = nameMap->loadFromFileExpected(tmpPath);
  QVERIFY(loadOk.has_value());
  QVERIFY(nameMap->resolveExpected(QStringLiteral("okBtn")).has_value());

  // Cleanup
  nameMap->unregisterName(QStringLiteral("okBtn"));
}

// ========================================================================
// Error Handling Tests
// ========================================================================

void TestNativeModeApi::testStructuredErrorMissingObjectId() {
  // Call qt.properties.get without objectId
  QJsonObject error = callExpectError("qt.properties.get", QJsonObject{{"name", "text"}});

  QEXPECT_THAT(
      error,
      AllOf(HasJsonField("code", Eq(static_cast<int>(JsonRpcError::kInvalidParams))),
            HasJsonField("message", QIsNotEmpty()), HasJsonField("data", HasJsonField("method"))));
}

void TestNativeModeApi::testStructuredErrorObjectNotFound() {
  // Call with a nonexistent objectId
  QJsonObject error =
      callExpectError("qt.objects.inspect", QJsonObject{{"objectId", "nonexistent/path/xyz"}});

  QEXPECT_THAT(error,
               AllOf(HasJsonField("code", Eq(static_cast<int>(ErrorCode::kObjectNotFound))),
                     HasJsonField("message", QIsNotEmpty()),
                     HasJsonField("data", AllOf(HasJsonField("objectId"), HasJsonField("hint")))));
}

void TestNativeModeApi::testDynamicWidgetCreationAndDestructionSafety() {
  auto* dynBtn = new QPushButton("Dynamic Button", m_testWindow);
  dynBtn->setObjectName("dynamicBtn");
  m_testWindow->layout()->addWidget(dynBtn);
  QApplication::processEvents();

  // Find the dynamically created widget
  QJsonObject searchParams;
  searchParams["objectName"] = "dynamicBtn";
  QJsonArray results =
      callResult("qt.objects.search", searchParams).toObject()["objects"].toArray();
  QEXPECT_THAT(results.size(), Eq(1));
  QString objectId = results[0].toObject()["objectId"].toString();
  QEXPECT_THAT(objectId, QIsNotEmpty());

  // Verify properties can be read
  QJsonObject getParams;
  getParams["objectId"] = objectId;
  getParams["name"] = "text";
  QJsonObject getRes = callResult("qt.properties.get", getParams).toObject();
  QEXPECT_THAT(getRes["value"].toString(), Eq("Dynamic Button"));

  // Now dynamically destroy the widget
  delete dynBtn;
  QApplication::processEvents();

  // Calling methods on the destroyed widget must safely return kObjectNotFound (-32001)
  QJsonObject inspectError =
      callExpectError("qt.objects.inspect", QJsonObject{{"objectId", objectId}});
  QEXPECT_THAT(inspectError["code"].toInt(), Eq(static_cast<int>(ErrorCode::kObjectNotFound)));

  QJsonObject propError = callExpectError("qt.properties.get", getParams);
  QEXPECT_THAT(propError["code"].toInt(), Eq(static_cast<int>(ErrorCode::kObjectNotFound)));

  QJsonObject clickError = callExpectError("qt.ui.click", QJsonObject{{"objectId", objectId}});
  QEXPECT_THAT(clickError["code"].toInt(), Eq(static_cast<int>(ErrorCode::kObjectNotFound)));
}

void TestNativeModeApi::testModalDialogWidgetInteraction() {
  QDialog modalDialog(m_testWindow);
  modalDialog.setObjectName("modalTestDialog");
  modalDialog.setWindowTitle("Modal Title");
  modalDialog.setModal(true);

  QVBoxLayout* layout = new QVBoxLayout(&modalDialog);
  QPushButton* closeBtn = new QPushButton("Close Modal", &modalDialog);
  closeBtn->setObjectName("closeModalBtn");
  layout->addWidget(closeBtn);
  connect(closeBtn, &QPushButton::clicked, &modalDialog, &QDialog::accept);

  modalDialog.show();
  QApplication::processEvents();

  // Verify modal dialog is discoverable and interactive
  QJsonObject searchParams;
  searchParams["objectName"] = "closeModalBtn";
  QJsonArray results =
      callResult("qt.objects.search", searchParams).toObject()["objects"].toArray();
  QEXPECT_THAT(results.size(), Eq(1));
  QString btnId = results[0].toObject()["objectId"].toString();

  // Click the close button via qt.ui.click
  QJsonValue clickRes = callResult("qt.ui.click", QJsonObject{{"objectId", btnId}});
  QEXPECT_THAT(clickRes.isObject(), IsTrue());
  QEXPECT_THAT(clickRes.toObject(), HasJsonField("ok", Eq(true)));
  QApplication::processEvents();

  // Dialog should now be closed / not visible
  QEXPECT_THAT(modalDialog.isVisible(), IsFalse());
}

// A top-level QWidget is parentless, so it is NOT a QObject child of the
// application -- exactly like a top-level QWindow. The startup scan already
// treats windows as extra roots (Probe::initialize), but never walked
// QApplication::topLevelWidgets(), so anything built before the probe attached
// stayed invisible to qt.objects.search. That is the ordinary shape of a main
// window built in main(), and it reproduced on qtPilot's own test_app: neither
// MainWindow nor its actions could be found, while a QML scene in the same
// process was fully visible.
void TestNativeModeApi::searchFindsPreExistingTopLevelWidget() {
  uninstallObjectHooks();  // stand in for "created before the probe attached"

  QWidget preExisting;
  preExisting.setObjectName(QStringLiteral("preExistingTopLevelWidget"));
  auto* child = new QWidget(&preExisting);
  child->setObjectName(QStringLiteral("preExistingChildWidget"));

  ObjectRegistry::instance()->scanAllExistingObjects();

  QEXPECT_THAT(
      ObjectRegistry::instance()->findByObjectName(QStringLiteral("preExistingTopLevelWidget")),
      NotNull());
  QEXPECT_THAT(
      ObjectRegistry::instance()->findByObjectName(QStringLiteral("preExistingChildWidget")),
      NotNull());

  // Restore the hooks BEFORE these widgets leave scope. Without the remove hook
  // live, their destruction is never reported and the registry keeps dangling
  // pointers that crash a later test -- which is exactly what happened when this
  // test first ran inside the full suite rather than on its own.
  installObjectHooks();
}

// qt.objects.tree walks from a root set that includes the application and every
// visible top-level QWindow -- but not top-level QWidgets, which are parentless
// too and therefore just as unreachable from the application. The result is a
// tree that shows a handful of application-owned objects while the entire widget
// hierarchy is missing: on qtPilot's own test_app the tree reported 5 objects
// where the (registry-backed) search reported 178.
//
// This is the same blind spot fixed for search in #33, in the other traversal.
void TestNativeModeApi::treeIncludesTopLevelWidgets() {
  QWidget topLevel;
  topLevel.setObjectName(QStringLiteral("treeRootWidget"));
  auto* child = new QWidget(&topLevel);
  child->setObjectName(QStringLiteral("treeChildWidget"));
  topLevel.show();
  QEXPECT_THAT(QTest::qWaitForWindowExposed(&topLevel), IsTrue());

  const QJsonObject envelope =
      callEnvelope(QStringLiteral("qt.objects.tree"), QJsonObject{{"maxDepth", 6}});
  const QString dumped = QString::fromUtf8(QJsonDocument(envelope).toJson(QJsonDocument::Compact));

  QEXPECT_THAT(dumped, AllOf(QStrContains("treeRootWidget"), QStrContains("treeChildWidget")));
}

namespace {

constexpr std::array<int, 45> kAllErrorCodes = {
    ErrorCode::kObjectNotFound,
    ErrorCode::kObjectStale,
    ErrorCode::kObjectNotWidget,
    ErrorCode::kNotGraphicsView,
    ErrorCode::kItemOccluded,
    ErrorCode::kNoActiveMenu,
    ErrorCode::kMenuItemNotFound,
    ErrorCode::kInvalidField,
    ErrorCode::kPropertyNotFound,
    ErrorCode::kPropertyReadOnly,
    ErrorCode::kPropertyTypeMismatch,
    ErrorCode::kMethodNotFound,
    ErrorCode::kMethodInvocationFailed,
    ErrorCode::kMethodArgumentMismatch,
    ErrorCode::kSignalNotFound,
    ErrorCode::kSubscriptionNotFound,
    ErrorCode::kWidgetNotVisible,
    ErrorCode::kWidgetNotEnabled,
    ErrorCode::kScreenCaptureError,
    ErrorCode::kNameNotFound,
    ErrorCode::kNameAlreadyExists,
    ErrorCode::kNameMapLoadError,
    ErrorCode::kNoActiveWindow,
    ErrorCode::kCoordinateOutOfBounds,
    ErrorCode::kNoFocusedWidget,
    ErrorCode::kKeyParseError,
    ErrorCode::kRefNotFound,
    ErrorCode::kRefStale,
    ErrorCode::kFormInputUnsupported,
    ErrorCode::kTreeTooLarge,
    ErrorCode::kFindTooManyResults,
    ErrorCode::kNavigateInvalid,
    ErrorCode::kConsoleNotAvailable,
    ErrorCode::kQmlNotAvailable,
    ErrorCode::kQmlContextNotFound,
    ErrorCode::kNotQmlItem,
    ErrorCode::kModelNotFound,
    ErrorCode::kModelIndexOutOfBounds,
    ErrorCode::kModelRoleNotFound,
    ErrorCode::kNotAModel,
    ErrorCode::kInvalidParentPath,
    ErrorCode::kItemNotFound,
    ErrorCode::kInvalidColumn,
    ErrorCode::kNotEditable,
    ErrorCode::kInvalidRegex,
};

constexpr bool allErrorCodesUnique() {
  for (size_t i = 0; i < kAllErrorCodes.size(); ++i) {
    for (size_t j = i + 1; j < kAllErrorCodes.size(); ++j) {
      if (kAllErrorCodes[i] == kAllErrorCodes[j]) {
        return false;
      }
    }
  }
  return true;
}

static_assert(allErrorCodesUnique(), "All ErrorCode::k* values must be unique");

}  // namespace

void TestNativeModeApi::testErrorCodesAreUnique() {
  QSet<int> uniqueCodes;
  for (int code : kAllErrorCodes) {
    uniqueCodes.insert(code);
  }
  QEXPECT_THAT(static_cast<size_t>(uniqueCodes.size()), Eq(kAllErrorCodes.size()));
}

void TestNativeModeApi::testObjectsTreeNonExistentRootThrows() {
  QJsonObject error =
      callExpectError("qt.objects.tree", QJsonObject{{"root", "nonexistent/root/xyz"}});
  QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(ErrorCode::kObjectNotFound))));
}

void TestNativeModeApi::testInspectInvalidPartsTypeThrows() {
  ObjectRegistry::instance()->scanExistingObjects(m_testWindow);
  QString id = ObjectRegistry::instance()->objectId(m_testButton);

  for (const QJsonValue& badParts :
       {QJsonValue(123), QJsonValue(true), QJsonValue(QJsonObject{{"a", 1}})}) {
    QJsonObject error =
        callExpectError("qt.objects.inspect", QJsonObject{{"objectId", id}, {"parts", badParts}});
    QEXPECT_THAT(error, HasJsonField("code", Eq(static_cast<int>(JsonRpcError::kInvalidParams))));
  }
}

void TestNativeModeApi::testSignalsSetLifecycle() {
  QJsonValue enableResult = callResult("qt.signals.setLifecycle", QJsonObject{{"enabled", true}});
  QEXPECT_THAT(enableResult.toObject(), HasJsonField("enabled", Eq(true)));

  QJsonValue disableResult = callResult("qt.signals.setLifecycle", QJsonObject{{"enabled", false}});
  QEXPECT_THAT(disableResult.toObject(), HasJsonField("enabled", Eq(false)));
}

void TestNativeModeApi::testEventsStartAndStop() {
  QJsonValue startResult = callResult("qt.events.start", QJsonObject());
  QEXPECT_THAT(startResult.toObject(), HasJsonField("capturing", Eq(true)));

  QJsonValue stopResult = callResult("qt.events.stop", QJsonObject());
  QEXPECT_THAT(stopResult.toObject(), HasJsonField("capturing", Eq(false)));
}

void TestNativeModeApi::testNamesSaveAndLoad() {
  QTemporaryDir tempDir;
  QEXPECT_THAT(tempDir.isValid(), IsTrue());
  const QString filePath = tempDir.filePath(QStringLiteral("names.json"));

  callResult("qt.names.register", QJsonObject{{"name", "savedBtn"}, {"path", "testWindow/btn"}});

  QJsonValue saveResult = callResult("qt.names.save", QJsonObject{{"filePath", filePath}});
  QEXPECT_THAT(saveResult.toObject(), HasJsonField("ok", Eq(true)));

  callResult("qt.names.unregister", QJsonObject{{"name", "savedBtn"}});
  QEXPECT_THAT(callResult("qt.names.list", QJsonObject()).toObject(),
               DoesNotHaveJsonField("savedBtn"));

  QJsonValue loadResult = callResult("qt.names.load", QJsonObject{{"filePath", filePath}});
  QEXPECT_THAT(loadResult.toObject(),
               AllOf(HasJsonField("ok", Eq(true)), HasJsonField("count", Ge(1))));
  QEXPECT_THAT(callResult("qt.names.list", QJsonObject()).toObject(),
               HasJsonField("savedBtn", QStrEq("testWindow/btn")));

  QJsonObject missingError = callExpectError(
      "qt.names.load", QJsonObject{{"filePath", tempDir.filePath(QStringLiteral("missing.json"))}});
  QEXPECT_THAT(missingError,
               HasJsonField("code", Eq(static_cast<int>(ErrorCode::kNameMapLoadError))));
}

QTEST_MAIN(TestNativeModeApi)
#include "test_native_mode_api.moc"
