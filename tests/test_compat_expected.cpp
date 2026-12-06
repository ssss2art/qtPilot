// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#include "core/compat_expected.h"

#include <memory>
#include <string>
#include <utility>

#include <QString>
#include <QtTest>

/// Tests for the std::expected stand-in used where the standard library has
/// no monadic <expected> (GCC 10/11/12 on long-term-support Linux targets).
///
/// The stand-in is compiled and tested on every platform, including those
/// where qtPilot::expected aliases std::expected, so a toolchain that needs it
/// never meets it untested.
namespace fallback = qtPilot::expected_fallback;

namespace {

fallback::expected<int, QString> parsePositive(int value) {
  if (value <= 0)
    return fallback::unexpected(QStringLiteral("not positive"));
  return value;
}

fallback::expected<void, QString> requireEven(int value) {
  if (value % 2 != 0)
    return fallback::unexpected(QStringLiteral("odd"));
  return {};
}

}  // namespace

class TestCompatExpected : public QObject {
  Q_OBJECT

 private slots:
  void holdsAValue() {
    const fallback::expected<int, QString> e = 42;
    QVERIFY(e.has_value());
    QVERIFY(static_cast<bool>(e));
    QCOMPARE(*e, 42);
    QCOMPARE(e.value(), 42);
  }

  void holdsAnError() {
    const fallback::expected<int, QString> e = fallback::unexpected(QStringLiteral("bad"));
    QVERIFY(!e.has_value());
    QVERIFY(!static_cast<bool>(e));
    QCOMPARE(e.error(), QStringLiteral("bad"));
  }

  void valueOnAnErrorThrowsBadExpectedAccessCarryingTheError() {
    const fallback::expected<int, QString> e = fallback::unexpected(QStringLiteral("bad"));
    bool threw = false;
    try {
      (void)e.value();
    } catch (const fallback::bad_expected_access<QString>& ex) {
      threw = true;
      QCOMPARE(ex.error(), QStringLiteral("bad"));
    }
    QVERIFY(threw);
  }

  void valueOrFallsBackOnlyOnError() {
    QCOMPARE(parsePositive(3).value_or(7), 3);
    QCOMPARE(parsePositive(-3).value_or(7), 7);
  }

  void arrowReachesTheValue() {
    const fallback::expected<std::string, int> e = std::string("abc");
    QCOMPARE(e->size(), std::size_t(3));
  }

  void movesAMoveOnlyValue() {
    fallback::expected<std::unique_ptr<int>, QString> e = std::make_unique<int>(5);
    fallback::expected<std::unique_ptr<int>, QString> moved = std::move(e);
    QVERIFY(moved.has_value());
    QCOMPARE(**moved, 5);
    std::unique_ptr<int> taken = std::move(moved).value();
    QCOMPARE(*taken, 5);
  }

  void copiesAndAssignsBetweenStates() {
    fallback::expected<int, QString> a = 1;
    fallback::expected<int, QString> b = fallback::unexpected(QStringLiteral("e"));
    a = b;
    QVERIFY(!a.has_value());
    QCOMPARE(a.error(), QStringLiteral("e"));
    b = 9;
    QVERIFY(b.has_value());
    QCOMPARE(*b, 9);
  }

  void andThenChainsValuesAndPassesErrorsThrough() {
    const auto doubled = [](int v) -> fallback::expected<QString, QString> {
      return QString::number(v * 2);
    };
    QCOMPARE(parsePositive(4).and_then(doubled).value(), QStringLiteral("8"));
    const auto failed = parsePositive(0).and_then(doubled);
    QVERIFY(!failed.has_value());
    QCOMPARE(failed.error(), QStringLiteral("not positive"));
  }

  void transformMapsTheValueAndCanProduceVoid() {
    QCOMPARE(parsePositive(4).transform([](int v) { return v + 1; }).value(), 5);
    int seen = 0;
    const fallback::expected<void, QString> done =
        parsePositive(6).transform([&seen](int v) { seen = v; });
    QVERIFY(done.has_value());
    QCOMPARE(seen, 6);
    QCOMPARE(parsePositive(0).transform([](int v) { return v + 1; }).error(),
             QStringLiteral("not positive"));
  }

  void transformErrorMapsOnlyTheError() {
    const auto toCode = [](const QString& message) { return message.size(); };
    const fallback::expected<int, int> mapped = parsePositive(0).transform_error(toCode);
    QCOMPARE(mapped.error(), 12);
    QCOMPARE(parsePositive(2).transform_error(toCode).value(), 2);
  }

  void orElseRecoversFromErrorsOnly() {
    const auto recover = [](const QString&) -> fallback::expected<int, QString> { return 0; };
    QCOMPARE(parsePositive(-1).or_else(recover).value(), 0);
    QCOMPARE(parsePositive(3).or_else(recover).value(), 3);
  }

  void voidSuccessAndError() {
    QVERIFY(requireEven(2).has_value());
    const auto odd = requireEven(3);
    QVERIFY(!odd.has_value());
    QCOMPARE(odd.error(), QStringLiteral("odd"));
  }

  void voidMonadicOperations() {
    QCOMPARE(
        requireEven(2).and_then([]() -> fallback::expected<int, QString> { return 10; }).value(),
        10);
    QCOMPARE(
        requireEven(3).and_then([]() -> fallback::expected<int, QString> { return 10; }).error(),
        QStringLiteral("odd"));
    QCOMPARE(requireEven(2).transform([]() { return 11; }).value(), 11);
    QCOMPARE(requireEven(3).transform_error([](const QString& m) { return m.size(); }).error(), 3);
    QVERIFY(requireEven(3)
                .or_else([](const QString&) -> fallback::expected<void, QString> { return {}; })
                .has_value());
  }

  void rvalueAndThenMovesTheValueIntoTheContinuation() {
    fallback::expected<std::unique_ptr<int>, QString> e = std::make_unique<int>(8);
    const auto out = std::move(e).and_then(
        [](std::unique_ptr<int> p) -> fallback::expected<int, QString> { return *p; });
    QCOMPARE(out.value(), 8);
  }

  void comparesWithValuesErrorsAndOtherExpecteds() {
    const fallback::expected<int, QString> a = 3;
    const fallback::expected<int, QString> b = 3;
    const fallback::expected<int, QString> c = fallback::unexpected(QStringLiteral("x"));
    QVERIFY(a == b);
    QVERIFY(a == 3);
    QVERIFY(!(a == c));
    QVERIFY(c == fallback::unexpected(QStringLiteral("x")));
  }

  void unexpectTagConstructsTheErrorInPlace() {
    const fallback::expected<int, std::string> e(fallback::unexpect, 3, 'z');
    QCOMPARE(e.error(), std::string("zzz"));
  }
};

QTEST_GUILESS_MAIN(TestCompatExpected)
#include "test_compat_expected.moc"
