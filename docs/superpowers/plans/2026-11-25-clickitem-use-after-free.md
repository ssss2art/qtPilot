# clickItem / sendKeys Use-After-Free Fix Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Stop the probe from crashing the target app when an action it drives (`qt.ui.clickItem`, `qt.ui.sendKeys`, any `InputSimulator` call) makes the app destroy the target view, model, widget, or row partway through the call.

**Architecture:** Synchronous handlers keep their contract (the call returns after the action ran), but they stop holding raw pointers and plain `QModelIndex`es across app code. The row data a caller gets back is read *before* acting. View, model, and widget are held as `QPointer`; the target row as `QPersistentModelIndex`; all of them are re-checked after every step that can run app code. When the target dies, the call still succeeds — the action did happen — and says so with `targetDestroyed: true` plus the stage it died in. `InputSimulator` takes its `QPointer` guard at function entry and checks it after every `processEvents()`.

**Tech Stack:** C++23, Qt 5.15 / Qt 6 Widgets, Qt Test with `QEXPECT_THAT` matchers (`tests/common/qt_matchers.h`), Python 3 / FastMCP tool docstrings.

**Spec:** No separate spec. The defect, from a crash dump of a large widgets desktop app (Qt 5.15.1, debug CRT): `qt.ui.clickItem` with the default `action: "click"` on a `QListView` inside a transient in-place editor popup. The click commits the editor; the app tears the popup down (list view and its `QStandardItemModel` included) during the click's trailing `processEvents()`. The handler then calls `ModelNavigator::indexToRowData(model, rowTarget, …)` on the freed model; `QModelIndex::parent()` makes a virtual call through freed memory (`0xdddd…` fill) and the process dies. Both `view` and `model` read back as freed in the dump.

## Global Constraints

- Work on a new branch from `origin/main` in a separate worktree. The checkout at `E:\AI-files\QtMcp-main` is on `fix/probe-teardown-null-signal-monitor` with an uncommitted `src/probe/core/probe.cpp` — do not touch it.
- Line numbers below are from `a48a0a4`; `origin/main` has moved (`qt.ui.clickItem` is at ~2429, its `indexToRowData` call at ~2644). Locate code by function / method name.
- Confidentiality (AGENTS.md, MANDATORY): never name the driven app, its vendor, or any tracker key in code, tests, commits, docs, or PR text. Describe it by shape only.
- Strict red/green TDD (AGENTS.md): every new test must be seen failing (crash counts) before the fix.
- Zero compiler warnings; zero pytest warnings.
- Response field names, exactly: `targetDestroyed` (bool, present only when true) and `destroyedDuring` (string). `destroyedDuring` values, exactly: `"expand"`, `"scrollTo"`, `"setCurrentIndex"`, `"click"`, `"doubleClick"`, `"edit"`, `"sendText"`, `"sendKeySequence"`.
- "Destroyed" covers both the object being deleted and the target row being removed from a live model (the persistent index went invalid).

## Review Focus

1. **Deletion via a queued call.** Real apps tear editors down with `deleteLater()` or a queued slot, which runs inside the simulator's `processEvents()`. Expect no crash and `targetDestroyed: true`. Pinned by Task 1's `ClickDestroysViewAndModel` test (queued connection).
2. **Model reset or row removal without deletion.** A `currentChanged` slot that clears the model leaves a plain `QModelIndex` dangling while view and model stay alive. Expect no crash and pre-action row data in the reply. Pinned by Task 1's `SelectRemovesTargetRow` test.
3. **Combo box whose own signal empties it.** `currentIndexChanged` → `clear()`. Expect no crash. Pinned by Task 1's `ComboSelectClearsCombo` test.
4. **`sendKeys` with both `text` and `sequence`, where the text closes the editor.** `"x\n"` commits; `sendKeySequence` must not then run on a dead widget. Pinned by Task 2's test.
5. **Target already dead before the first `processEvents()` returns.** A queued delete is pending when `InputSimulator` is called. Expect a silent return, no crash. Pinned by Task 3's tests.

---

## Build & test reference

Set up once (Task 1, Step 1). From Git Bash, in the worktree:

```bash
QT=E:/git/_hog4/hog_dependencies/win64_vc16/qt/5.15.1/debug_shared
cmake -S . -B build/dbg -G "Visual Studio 18 2026" -A x64 -T v143 \
      -DQTPILOT_QT_DIR=$QT -DQTPILOT_BUILD_TESTS=ON
cmake --build build/dbg --config Debug --target <test_target>
cmd //c "set PATH=E:\git\_hog4\hog_dependencies\win64_vc16\qt\5.15.1\debug_shared\bin;%PATH% && set QT_PLUGIN_PATH=E:\git\_hog4\hog_dependencies\win64_vc16\qt\5.15.1\debug_shared\plugins && set QT_QPA_PLATFORM=minimal && set QTPILOT_ENABLED=0 && build\dbg\bin\Debug\<test_target>.exe"
```

v143 is required: upstream needs C++23 (v142 can't), and v145 fails on Qt 5.15.1 headers. A debug CRT build is what makes the bug crash deterministically: freed memory is filled with `0xdd`. Before the last task, also run the full suite with `ctest --test-dir build/dbg -C Debug --output-on-failure` (same `PATH`/`QT_PLUGIN_PATH`), plus a Qt 6 build if one is configured.

---

### Task 1: `qt.ui.clickItem` survives destruction of its target

**Files:**
- Modify: `src/probe/api/native_mode_api.cpp`, the `qt.ui.clickItem` lambda in `NativeModeApi::registerUiMethods` (a48a0a4: lines 2301-2523)
- Modify: `python/src/qtpilot/tools/native.py`, `qt_ui_clickItem` docstring (~line 959)
- Modify: `docs/MCP-TOOLS.md`, the `qt_ui_clickItem` entry
- Test: `tests/test_model_navigator.cpp`

**Interfaces:**
- Consumes: `ModelNavigator::indexToRowData(QAbstractItemModel*, const QModelIndex&, QList<int> roles) -> QJsonObject` (unchanged); `ResponseEnvelope::wrap`; `InputSimulator::mouseClick` / `mouseDoubleClick` (unchanged signatures).
- Produces: `qt.ui.clickItem` reply = the existing `{path, cells, …, found: true, action, itemPath?}`, **read before the action runs**, plus `targetDestroyed: true` and `destroyedDuring: <stage>` when the target died. Error behaviour unchanged.

- [ ] **Step 1: Create the worktree and confirm the suite is green**

```bash
cd /e/AI-files/QtMcp-main
git fetch origin
git worktree add ../QtMcp-clickitem-uaf -b fix/clickitem-use-after-free origin/main
cd ../QtMcp-clickitem-uaf
```

Configure and build `test_model_navigator` per the reference above and run it. Expected: all tests PASS. If anything fails on a clean `origin/main`, stop and report it; don't build on a red baseline.

- [ ] **Step 2: Write the failing tests**

Add to the `// qt.ui.clickItem JSON-RPC handler` slot list in `TestModelNavigator` and implement. Each test builds its own view and model with `new`, no parent, so the app-side slot can delete them; it registers them with `ObjectRegistry::instance()->scanExistingObjects(...)` the way `testApiUiClickItemComboBoxSelectsValue` does, and holds `QPointer`s to check what happened.

```cpp
void testApiUiClickItemClickDestroysViewAndModel();
void testApiUiClickItemDoubleClickDestroysViewAndModel();
void testApiUiClickItemSelectRemovesTargetRow();
void testApiUiClickItemComboSelectClearsCombo();
```

`testApiUiClickItemClickDestroysViewAndModel`: a `QListView` over a `QStandardItemModel` with rows `"Row0"`, `"Row1"`, `"Row2"`. Connect `QAbstractItemView::clicked` with **`Qt::QueuedConnection`** to a slot that deletes the view and then the model. A queued slot is how a popup-editor teardown reaches the probe: it runs inside `InputSimulator`'s trailing `processEvents()`. Call `qt.ui.clickItem` with `{"objectId": id, "path": [1], "action": "click"}`. Assert:

```cpp
QEXPECT_THAT(result, HasJsonField("found", true));
QEXPECT_THAT(result, HasJsonField("action", "click"));
QEXPECT_THAT(result, HasJsonField("targetDestroyed", true));
QEXPECT_THAT(result, HasJsonField("destroyedDuring", "click"));
QEXPECT_THAT(result["path"].toArray(), Eq(QJsonArray{1}));
QEXPECT_THAT(result["cells"].toArray().at(0).toObject(), HasJsonField("display", "Row1"));
QEXPECT_THAT(safeView.isNull(), Eq(true));
QEXPECT_THAT(safeModel.isNull(), Eq(true));
```

`testApiUiClickItemDoubleClickDestroysViewAndModel`: same, using `doubleClicked` and `"action": "doubleClick"`; expect `destroyedDuring == "doubleClick"`.

`testApiUiClickItemSelectRemovesTargetRow`: `QTableView` over a fresh 3×2 model. Connect `selectionModel()->currentChanged` (direct connection) to `model->removeRows(0, model->rowCount())`. Call with `{"path": [1], "action": "select"}`. Assert `found == true`, `targetDestroyed == true`, `destroyedDuring == "setCurrentIndex"`, and first cell display `"B1"` (read before the action); the view is still alive.

`testApiUiClickItemComboSelectClearsCombo`: a `QComboBox` with `{"Alpha","Beta","Gamma"}`; connect `currentIndexChanged(int)` to `combo->clear()` via `Qt::QueuedConnection`, so it doesn't re-enter its own setter. Make the call with `{"itemPath": ["Beta"], "action": "select"}`, then `QCoreApplication::processEvents()`. Assert `found == true` and first cell display `"Beta"`; no crash. The clear lands after the reply here, which pins Review Focus 3 — reading row data before the action is what makes this safe. Then add a second call, `{"itemPath": ["Alpha"]}` on the now-empty combo, and assert it fails with `ErrorCode::kItemNotFound`. That proves the probe treats the cleared model as empty, not stale.

- [ ] **Step 3: Run the tests to verify they fail**

Run `test_model_navigator.exe testApiUiClickItemClickDestroysViewAndModel` (one test at a time, since a crash ends the binary). Expected: an access violation in `QModelIndex::parent` / `ModelNavigator::indexToRowData` (non-zero exit, no PASS line). Same for the double-click test. The select test is expected to fail by crashing, or on the `targetDestroyed` assertion. The combo test may already pass; that's acceptable, and it's kept as a regression pin.

- [ ] **Step 4: Fix the handler**

Restructure the action half of the lambda, everything after the `colCount` validation. Keep all existing validation and error paths byte-for-byte.

1. Build the reply first: `QJsonObject result = ModelNavigator::indexToRowData(model, rowTarget, {Qt::DisplayRole});` then `found`, `action`, `itemPath` as today. Delete the old tail call.
2. Take `QPointer<QAbstractItemView> safeView(view)`, `QPointer<QComboBox> safeCombo(combo)`, `QPointer<QAbstractItemModel> safeModel(model)`, and `const QPersistentModelIndex target(model->index(rowTarget.row(), column, rowTarget.parent()))`. For `edit`, also make a `QPersistentModelIndex editTarget` for `editIdx`; build it after the existing editable check, which can still throw.
3. One local `alive()` lambda: `(safeView || safeCombo) && safeModel && target.isValid()`. Check `safeModel` first, so a persistent index on a dead model is never dereferenced.
4. One local `finish(const char* stage)` lambda: when `stage` is non-null, it sets `targetDestroyed: true` and `destroyedDuring: stage`, then returns `envelopeToString(ResponseEnvelope::wrap(result, objectId))`.
5. Walk the action steps, using only `safeView` / `safeCombo` / `target` from here on, and call `if (!alive()) return finish("<stage>");` after each one:
   - **expand:** collect the ancestors of `target` into a `QList<QPersistentModelIndex>` first, then `expand` each one, checking `alive()` before each call.
   - **scrollTo**, **setCurrentIndex**, and the input call itself: `"click"`, `"doubleClick"`, or `"edit"` (after `view->edit`).
   - **combo:** `safeCombo->setCurrentIndex(target.row())` → stage `"setCurrentIndex"`.
6. Read `visualRect(target)` and `viewport()` from `safeView` only after the `setCurrentIndex` check.
7. The normal return is `finish(nullptr)`.

The stage name records the last step that ran, so `select` reports `"setCurrentIndex"`, as its test expects.

- [ ] **Step 5: Run the tests to verify they pass**

Run the four new tests, then the whole `test_model_navigator` binary. Expected: all PASS, including the existing `testApiUiClickItem*` tests (`ClickAction`, `DoubleClickAction`, `EditOpensEditor`, `ExpandsAncestors`, the combo tests). Their post-call `currentIndex` assertions prove the call is still synchronous.

- [ ] **Step 6: Document the new reply fields**

In the `qt_ui_clickItem` docstring in `native.py`, add one sentence: if the action makes the app destroy the view, model or row, the call still succeeds, returns the row as it was before the action, and adds `targetDestroyed: true` and `destroyedDuring` (the step it died in). Add the same two fields to the `qt_ui_clickItem` reply description in `docs/MCP-TOOLS.md`. Run `pytest python -q`. Expected: pass with zero warnings; if a docstring snapshot test fails, update the snapshot.

- [ ] **Step 7: Commit**

```bash
git add src/probe/api/native_mode_api.cpp tests/test_model_navigator.cpp python/src/qtpilot/tools/native.py docs/MCP-TOOLS.md
git commit -m "fix(probe): clickItem no longer touches a view/model its action destroyed"
```

---

### Task 2: `qt.ui.sendKeys` stops using a widget its text destroyed

**Files:**
- Modify: `src/probe/api/native_mode_api.cpp`, `handleUiSendKeys` (a48a0a4: lines 937-1016)
- Test: `tests/test_native_mode_api.cpp`, next to the existing `qt.ui.sendKeys` test (~line 1142)

**Interfaces:**
- Consumes: `InputSimulator::sendText` / `sendKeySequence` (unchanged signatures).
- Produces: the `qt.ui.sendKeys` reply is unchanged on success, plus `targetDestroyed: true` and `destroyedDuring: "sendText" | "sendKeySequence"` when the target died. This applies on all three branches (graphics item, quick item, widget).

- [ ] **Step 1: Write the failing tests**

```cpp
void testApiUiSendKeysTextDestroysWidgetBeforeSequence();
void testApiUiSendKeysTextDestroysGraphicsView();
```

`testApiUiSendKeysTextDestroysWidgetBeforeSequence`: a parentless `QLineEdit`, registered. Connect `returnPressed` via `Qt::QueuedConnection` to `delete lineEdit`; the queued slot runs in `sendText`'s trailing `processEvents()`. Call `qt.ui.sendKeys` with `{"objectId": id, "text": "x\n", "sequence": "Ctrl+A"}`. Assert `ok == true`, `targetDestroyed == true`, `destroyedDuring == "sendText"`, and the `QPointer` is null.

`testApiUiSendKeysTextDestroysGraphicsView`: a `QGraphicsView` + scene + focusable `QGraphicsObject`, built like the existing graphics-item tests in `tests/test_graphics_view.cpp`; reuse that file's helper item type if one exists. Install an event filter on the viewport that, on a `Key_Return` `KeyPress`, posts a queued `delete view`. Same call as above, with `objectId` = the item. Assert no crash, `targetDestroyed == true`, and that `viewObjectId` is absent.

- [ ] **Step 2: Run the tests to verify they fail**

Run `test_native_mode_api.exe` with each test name. Expected: access violation in `sendKeySequence` → `setFocus`, or in `ObjectRegistry::objectId`.

- [ ] **Step 3: Fix `handleUiSendKeys`**

On each branch, hold the target in a `QPointer` (`QGraphicsView`, `QQuickWindow`, `QWidget`) before the first `InputSimulator` call. If it is null after `sendText`, return the branch's normal reply with `targetDestroyed` / `destroyedDuring: "sendText"`, and skip `sendKeySequence`. Likewise after `sendKeySequence`. In the graphics branch, compute `viewObjectId` only while the view is alive, and omit the key when it isn't.

- [ ] **Step 4: Run the tests to verify they pass**

Run the whole `test_native_mode_api` binary, `test_graphics_view` and `test_input_modifiers`. Expected: all PASS.

- [ ] **Step 5: Commit**

```bash
git add src/probe/api/native_mode_api.cpp tests/test_native_mode_api.cpp
git commit -m "fix(probe): sendKeys stops before a key sequence when its text destroyed the target"
```

---

### Task 3: `InputSimulator` guards from function entry

**Files:**
- Modify: `src/probe/interaction/input_simulator.cpp`
- Test: `tests/test_ui_interaction.cpp`

**Interfaces:**
- Consumes / Produces: no signature changes. Every `InputSimulator` function still returns `void` and returns early, silently, once its target is gone. Callers (Tasks 1 and 2) detect that through their own `QPointer`s.

**Rule to apply to every `QWidget*` / `QWindow*` overload in the file:** create the `QPointer` guard right after the null check, before the first `activateWindow` / `setFocus` / `processEvents`. After every `processEvents()` or `sendEvent()` that is followed by more use of the target, `if (!guard) return;` (or `break` in loops). Compute `mapToGlobal` / `rect()` only after a guard check.

Known violations at a48a0a4:
- `mouseClickAt`: `processEvents` at 38 and 40, then `setFocus` and `mapToGlobal`, all before the guard at 44.
- `mouseDoubleClick`: guard at 75, but `mapToGlobal` at 77 is not checked after the `processEvents` at 73.
- `sendText`: `processEvents` at 117, guard at 119, but the guard is not checked before the loop.
- `sendKeySequence`: `processEvents` at 166, then `sendKey`, which uses the widget, with no check.
- `sendKey`: `processEvents` at 186, guard at 188, no check before `sendEvent` at 190.
- Also audit `mousePress`, `mouseRelease`, `mouseMove`, `scroll` and `mouseDrag` (the widget overloads, a48a0a4 lines 214-340), and every `QWindow` overload (lines 344-524), against the same rule.

- [ ] **Step 1: Write the failing tests**

```cpp
void testMouseClickTargetDeletedDuringPreparation();
void testMouseDoubleClickTargetDeletedDuringPreparation();
void testSendKeyTargetDeletedDuringPreparation();
void testSendKeySequenceTargetDeletedDuringPreparation();
void testSendTextTargetDeletedDuringPreparation();
```

Each test creates a parentless `QPushButton` (or a `QLineEdit` for the key tests), shows it, and holds a `QPointer` to it. It then posts the deletion with `QMetaObject::invokeMethod(qApp, [p] { delete p.data(); }, Qt::QueuedConnection)`, so the delete runs in the function's first `processEvents()`. Then it calls the function under test. Assert no crash and `QPointer::isNull() == true`. The test name says which function.

- [ ] **Step 2: Run the tests to verify they fail**

Run `test_ui_interaction.exe` with each test name. Expected: access violation (in `setFocus`, `mapToGlobal` or `sendEvent`) for at least `mouseClick`, `mouseDoubleClick`, `sendKey` and `sendKeySequence`. A test that already passes stays as a regression pin.

- [ ] **Step 3: Apply the rule**

Apply it across `input_simulator.cpp` as stated above, with no behaviour change when the target survives.

- [ ] **Step 4: Run the tests to verify they pass**

Run the whole `test_ui_interaction` binary, plus `test_held_mouse_gestures`, `test_input_modifiers` and `test_qwindow_input`. Expected: all PASS.

- [ ] **Step 5: Commit**

```bash
git add src/probe/interaction/input_simulator.cpp tests/test_ui_interaction.cpp
git commit -m "fix(probe): InputSimulator guards its target from entry, across every processEvents"
```

---

### Task 4: Full verification and live check

**Files:** none changed unless verification finds something.

- [ ] **Step 1: Run the full C++ suite**

`ctest --test-dir build/dbg -C Debug --output-on-failure` (with `PATH` / `QT_PLUGIN_PATH` as in the reference). Expected: 100% pass, with zero new warnings in the build log. If a Qt 6 build directory is configured, run its suite too.

- [ ] **Step 2: Run the Python suite**

`pytest python -q`. Expected: pass, zero warnings.

- [ ] **Step 3: Live check against the original crash shape**

Build `qtPilot-probe-qt5.15d.dll` from the worktree and inject it into the large Qt 5.15 widgets desktop app. Open an in-place editor whose choices are a `QListView` that closes when you pick from it. Call `qt_ui_clickItem` on that list with `path: [<n>]` (default action `click`). Expected: the app keeps running, the choice is applied, and the reply has `targetDestroyed: true`, `destroyedDuring: "click"` and the picked row's display text. Do not record the app's name anywhere in the repo.

- [ ] **Step 4: Hand off**

Use superpowers:finishing-a-development-branch. The PR text describes the fix by shape only (see Global Constraints).
