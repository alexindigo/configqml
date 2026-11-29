// SPDX-License-Identifier: LGPL-3.0-or-later
#include "configoverlayeditor.h"
#include "configstorehandle.h"
#include "compatfixture.h"
#include "storeprobe.h"
#include "confignumber.h"
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QSaveFile>
#include <QProcess>
#include <QSemaphore>
#include <QScopeGuard>
#include <limits>
#include <stdexcept>
using namespace configqml;
using D = ConfigDescriptor;
using T = D::Type;
namespace {
ConfigStoreOptions baseOptions(const QString &file = {}) {
    auto optional = D::leaf(T::String, QString());
    optional.defaultValue.reset();
    optional.optional = true;
    auto object = D::leaf(T::Record, QVariantMap{{"a", 1}, {"b", 2}});
    object.fields = {{"a", D::leaf(T::SafeInteger, 0)}, {"b", D::leaf(T::SafeInteger, 0)}};
    ConfigStoreOptions o;
    o.autoSave = false;
    o.schema = ConfigSchema(
        D::group({{"settings", D::group({{"volume", D::leaf(T::SafeInteger, 1)},
                                         {"object", object},
                                         {"optional", optional},
                                         {"list", D::list(D::leaf(T::SafeInteger, 0), {1, 2})}})},
                  {"extra", D::group({{"n", D::leaf(T::SafeInteger, 0)}})}}));
    o.layers = {{"user",
                 ConfigLayerKind::File,
                 ConfigAdmissionPolicy::FieldFallback,
                 {{"base", {"settings"}, {}}, {"extra", {"extra"}, {}}},
                 true}};
    if (!file.isEmpty())
        o.jsonFiles = {{"user", "base", file}};
    return o;
}
ConfigStoreOptions mainOptions(const QString &file = {}) {
    auto row = D::leaf(T::Record, QVariantMap{{"id", QString()}});
    row.fields = {{"id", D::leaf(T::String, QString())}};
    ConfigStoreOptions o;
    o.autoSave = false;
    o.schema =
        ConfigSchema(D::group({{"rows", D::list(row, {})}, {"other", D::leaf(T::SafeInteger, 0)}}));
    o.layers = {
        {"user",
         ConfigLayerKind::File,
         ConfigAdmissionPolicy::FieldFallback,
         {{"main",
           {},
           {{"rows",
             QVariantList{QVariantMap{
                 {"id", "x"},
                 {"instanceSettings",
                  QVariantMap{{"volume", 2}, {"opaque", QVariantMap{{"keep", false}}}}}}}}}}},
         true}};
    if (!file.isEmpty())
        o.jsonFiles = {{"user", "main", file}};
    return o;
}
ConfigOverlayOptions selection(ConfigStore &main, ConfigStoreHandle *base,
                               ConfigOverlayMode mode = ConfigOverlayMode::Editor) {
    ConfigOverlayOptions o;
    o.mode = mode;
    o.base = base;
    o.ownerPath = {"rows"};
    o.ownerGeneration = main.info(o.ownerPath).publicationGeneration;
    o.entryPath = {{ConfigValueSelector::Kind::Index, {}, 0}};
    o.identityPath = {{ConfigValueSelector::Kind::Key, "id"}};
    o.identityValue = QString("x");
    o.overrideKey = "instanceSettings";
    return o;
}
ConfigOverlayEditor *open(ConfigStore &main, const ConfigOverlayOptions &options) {
    ConfigOverlayEditor *editor = nullptr;
    const auto connection =
        QObject::connect(&main, &ConfigStore::overlayOpened, &main,
                         [&](quint64, ConfigOverlayEditor *created) { editor = created; });
    const auto result = compat::request(main, [&] { return main.openOverlay(options); });
    QObject::disconnect(connection);
    if (result.status != "opened" || !editor)
        qFatal("overlay open failed: %s", qPrintable(result.error.code));
    return editor;
}
int held(ConfigStore &store) {
    int count = -1;
    QEventLoop loop;
    ConfigStoreTestAccess::run(
        store, [&](ConfigWorker &w) { count = w.heldOverlayLeases(); }, &loop,
        [&] { loop.quit(); });
    QTimer::singleShot(1000, &loop, &QEventLoop::quit);
    loop.exec();
    if (count < 0)
        qFatal("worker probe timeout");
    return count;
}
int persistedVolume(ConfigStore &store) {
    auto value = std::make_shared<std::atomic_int>(-1);
    QEventLoop loop;
    ConfigStoreTestAccess::run(
        store,
        [value](ConfigWorker &w) {
            const auto id =
                w.backend()->submit({ConfigBackendRequest::Operation::Read, "main", {}, {}});
            const auto raw = decodeMemoryValue(w.backend()->take(id)->bytes);
            value->store(raw.value("rows")
                             .toList()[0]
                             .toMap()
                             .value("instanceSettings")
                             .toMap()
                             .value("volume")
                             .toInt());
        },
        &loop, [&] { loop.quit(); });
    QTimer::singleShot(1000, &loop, &QEventLoop::quit);
    loop.exec();
    return value->load();
}
bool pendingBackend(ConfigStore &store) {
    auto pending = std::make_shared<std::atomic_bool>(false);
    QEventLoop loop;
    ConfigStoreTestAccess::run(
        store, [pending](auto &w) { pending->store(!w.backend()->pending().isEmpty()); }, &loop,
        [&] { loop.quit(); });
    QTimer::singleShot(1000, &loop, &QEventLoop::quit);
    loop.exec();
    return pending->load();
}
} // namespace
class OverlayTest : public QObject {
    Q_OBJECT
private slots:
    void shardedMainEffectCompletion_data() {
        QTest::addColumn<bool>("ownerFirst");
        QTest::addColumn<bool>("refuseRestore");
        QTest::newRow("settings-first") << true << false;
        QTest::newRow("plugin-first") << false << false;
        QTest::newRow("settings-first-refusal") << true << true;
        QTest::newRow("plugin-first-refusal") << false << true;
    }
    void shardedMainEffectCompletion() {
        QFETCH(bool, ownerFirst);
        QFETCH(bool, refuseRestore);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto legacyFile = dir.filePath("settings.json");
        const auto barFile = dir.filePath("bar.json");
        const auto idleFile = dir.filePath("idle.json");
        const auto hooksFile = dir.filePath("hooks.json");
        compat::put(legacyFile, "{}");
        compat::put(barFile,
                    "{\"widgets\":{\"left\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":2,"
                    "\"opaque\":\"selected\"}},"
                    "{\"id\":\"x\",\"instanceSettings\":{\"volume\":6,\"opaque\":\"sibling\"}},"
                    "{\"id\":\"x\",\"instanceSettings\":{\"opaque\":\"inherited\"}}]}}");
        compat::put(idleFile, "{\"customCommands\":\"[]\",\"opaque\":false}");
        compat::put(hooksFile, "{\"screenLock\":\"\",\"screenUnlock\":\"\",\"opaque\":0}");
        auto row = D::leaf(T::Record, QVariantMap{{"id", QString()}});
        row.fields = {{"id", D::leaf(T::String, QString())}};
        ConfigStoreOptions options;
        options.autoSave = false;
        options.schema = ConfigSchema(
            D::group({{"bar", D::group({{"widgets", D::group({{"left", D::list(row, {})}})}})},
                      {"idle", D::group({{"customCommands", D::leaf(T::String, "[]")}})},
                      {"hooks", D::group({{"screenLock", D::leaf(T::String, "")},
                                          {"screenUnlock", D::leaf(T::String, "")}})}}));
        options.layers = {{"legacy",
                           ConfigLayerKind::File,
                           ConfigAdmissionPolicy::FieldFallback,
                           {{"legacy", {}, {}}},
                           false},
                          {"user",
                           ConfigLayerKind::File,
                           ConfigAdmissionPolicy::FieldFallback,
                           {{"bar", {"bar"}, {}}, {"idle", {"idle"}, {}}, {"hooks", {"hooks"}, {}}},
                           true}};
        options.jsonFiles = {{"legacy", "legacy", legacyFile},
                             {"user", "bar", barFile},
                             {"user", "idle", idleFile},
                             {"user", "hooks", hooksFile}};
        auto refuse = std::make_shared<std::atomic_bool>(false);
        options.admission = [refuse](const ConfigInput &input) {
            return *refuse && input.path == ConfigPath({"bar", "widgets", "left"})
                       ? QString("restore-refused")
                       : QString();
        };
        std::unique_ptr<ConfigStore> mainOwner, baseOwner;
        if (ownerFirst) {
            mainOwner = std::make_unique<ConfigStore>(options);
            baseOwner = std::make_unique<ConfigStore>(baseOptions());
        } else {
            baseOwner = std::make_unique<ConfigStore>(baseOptions());
            mainOwner = std::make_unique<ConfigStore>(options);
        }
        auto &main = *mainOwner;
        auto &base = *baseOwner;
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        const ConfigPath ownerPath{"bar", "widgets", "left"};
        auto selected = selection(main, base.scope({"settings"}), ConfigOverlayMode::Live);
        selected.ownerPath = ownerPath;
        QList<ConfigOverlayEditor *> contexts;
        for (int i = 0; i < 3; ++i) {
            selected.entryPath = {{ConfigValueSelector::Kind::Index, {}, i}};
            selected.ownerGeneration = main.info(ownerPath).publicationGeneration;
            contexts.append(open(main, selected));
        }
        selected.entryPath = {{ConfigValueSelector::Kind::Index, {}, 0}};
        selected.mode = ConfigOverlayMode::Editor;
        auto *page = open(main, selected);
        QVERIFY(page->setValue({"volume"}, 4).accepted);
        QCOMPARE(compat::request(main, [&] { return page->apply(); }).status, QString("saved"));
        page->detach();
        delete page;
        auto *runtime = contexts.first();
        QVERIFY(runtime->setValue({"volume"}, 0).accepted);
        QCOMPARE(compat::request(main, [&] { return main.saveSelected({ownerPath}); }).status,
                 QString("saved"));

        QList<quint64> invoked, signalled, callbacks;
        connect(&main, &ConfigStore::completed, this,
                [&](const ConfigResult &result) { signalled.append(result.requestId); });
        const auto complete = [&](const ConfigResult &result) {
            callbacks.append(result.requestId);
        };
        const auto hooks = [&](bool enabled) {
            invoked.append(
                main.setUser({"idle", "customCommands"}, enabled ? "[1]" : "[]", this, complete)
                    .requestId);
            invoked.append(
                main.setUser({"hooks", "screenLock"}, enabled ? "kill" : "", this, complete)
                    .requestId);
            invoked.append(
                main.setUser({"hooks", "screenUnlock"}, enabled ? "kill" : "", this, complete)
                    .requestId);
            invoked.append(main.save(this, complete));
        };
        hooks(false);
        QTRY_COMPARE(callbacks.size(), 4);
        *refuse = refuseRestore;
        // The restore is queued while the preceding full save/effect is in flight.
        // Holding ingress makes the queued suffix deterministic, not time-based.
        ConfigStoreTestAccess::run(main, [](auto &w) { w.holdInputs(true); });
        const auto restoredWrite = runtime->setValue({"volume"}, 1).requestId;
        invoked.append(restoredWrite);
        invoked.append(main.saveSelected({ownerPath}, this, complete));
        hooks(true);
        ConfigStoreTestAccess::run(main, [](auto &w) { w.holdInputs(false); });
        auto expectedCallbacks = invoked;
        expectedCallbacks.removeAll(restoredWrite);
        QTRY_COMPARE_WITH_TIMEOUT(callbacks.size(), expectedCallbacks.size(), 3000);
        QCOMPARE(signalled, invoked);
        QCOMPARE(callbacks, expectedCallbacks);
        const auto bar = ConfigJsonCodec().decode(compat::bytes(barFile), "bar").raw;
        auto expectedBar =
            ConfigJsonCodec()
                .decode("{\"widgets\":{\"left\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":4,"
                        "\"opaque\":\"selected\"}},"
                        "{\"id\":\"x\",\"instanceSettings\":{\"volume\":6,\"opaque\":\"sibling\"}},"
                        "{\"id\":\"x\",\"instanceSettings\":{\"opaque\":\"inherited\"}}]}}",
                        "bar")
                .raw;
        auto rows = expectedBar.value("widgets").toMap().value("left").toList();
        auto first = rows[0].toMap();
        auto overrides = first.value("instanceSettings").toMap();
        if (refuseRestore)
            overrides["volume"] =
                ConfigJsonCodec().decode("{\"volume\":0}", "bar").raw.value("volume");
        else
            overrides.remove("volume");
        first["instanceSettings"] = overrides;
        rows[0] = first;
        expectedBar["widgets"] = QVariantMap{{"left", rows}};
        QCOMPARE(bar, expectedBar);
        QCOMPARE(ConfigJsonCodec().decode(compat::bytes(idleFile), "idle").raw,
                 (QVariantMap{{"customCommands", "[1]"}, {"opaque", false}}));
        const auto hooksRaw = ConfigJsonCodec().decode(compat::bytes(hooksFile), "hooks").raw;
        QCOMPARE(hooksRaw.value("screenLock").toString(), QString("kill"));
        QCOMPARE(hooksRaw.value("screenUnlock").toString(), QString("kill"));
        QCOMPARE(hooksRaw.value("opaque").value<ConfigNumber>().token(), QString("0"));
        QCOMPARE(compat::bytes(legacyFile), QByteArray("{}"));
        QCOMPARE(runtime->value({"volume"}).toInt(), refuseRestore ? 0 : 1);
        QCOMPARE(contexts[1]->value({"volume"}).toInt(), 6);
        QCOMPARE(contexts[2]->value({"volume"}).toInt(), 1);
        QCOMPARE(main.failures().size(), refuseRestore ? 1 : 0);
        if (refuseRestore)
            QCOMPARE(main.failures().first().error.code, QString("restore-refused"));
        QCOMPARE(compat::request(main, [&] { return main.close(); }).status,
                 QString("nothing_to_save"));
    }
    void concurrentLiveSelectedCompletion_data() {
        QTest::addColumn<bool>("ownerFirst");
        QTest::addColumn<QString>("schedule");
        for (bool ownerFirst : {false, true})
            for (const auto &schedule : {"ordinary", "held-base", "held-owner", "held-inputs"})
                QTest::newRow(qPrintable(QString("%1-%2").arg(ownerFirst).arg(schedule)))
                    << ownerFirst << QString(schedule);
    }
    void concurrentLiveSelectedCompletion() {
        QFETCH(bool, ownerFirst);
        QFETCH(QString, schedule);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto file = dir.filePath("main.json");
        compat::put(file, "{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":2,"
                          "\"opaque\":{\"keep\":false}}}],\"other\":0}");
        std::unique_ptr<ConfigStore> mainOwner, baseOwner;
        if (ownerFirst) {
            mainOwner = std::make_unique<ConfigStore>(mainOptions(file));
            baseOwner = std::make_unique<ConfigStore>(baseOptions());
        } else {
            baseOwner = std::make_unique<ConfigStore>(baseOptions());
            mainOwner = std::make_unique<ConfigStore>(mainOptions(file));
        }
        auto &main = *mainOwner;
        auto &base = *baseOwner;
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        auto *live = open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
        QVERIFY(live->setValue({"volume"}, 0).accepted);
        QCOMPARE(compat::request(main, [&] { return main.saveSelected({{"rows"}}); }).status,
                 QString("saved"));
        // Independent exact readers create the same automatic follow-up captures
        // as separate page/runtime consumers without sharing a presentation owner.
        open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::View));
        if (schedule == "held-base")
            ConfigStoreTestAccess::run(base, [](auto &w) { w.holdOverlayLeases(true); });
        if (schedule == "held-owner")
            ConfigStoreTestAccess::run(main, [](auto &w) { w.holdOverlayLeases(true); });
        if (schedule == "held-inputs")
            ConfigStoreTestAccess::run(main, [](auto &w) { w.holdInputs(true); });
        QList<quint64> invoked, signalled, callbacks;
        connect(&main, &ConfigStore::completed, this,
                [&](const ConfigResult &result) { signalled.append(result.requestId); });
        const auto complete = [&](const ConfigResult &result) {
            callbacks.append(result.requestId);
        };
        for (int i = 1; i <= 3; ++i)
            invoked.append(main.setUser({"other"}, i, this, complete).requestId);
        invoked.append(main.save(this, complete));
        const auto writeId = live->setValue({"volume"}, 1).requestId;
        invoked.append(writeId);
        invoked.append(main.saveSelected({{"rows"}}, this, complete));
        auto callbackIds = invoked;
        callbackIds.removeAll(writeId);
        if (schedule == "held-base") {
            QTRY_VERIFY(held(base) > 0);
            ConfigStoreTestAccess::run(base, [](auto &w) { w.holdOverlayLeases(false); });
        }
        if (schedule == "held-owner") {
            QTRY_VERIFY(held(main) > 0);
            ConfigStoreTestAccess::run(main, [](auto &w) { w.holdOverlayLeases(false); });
        }
        if (schedule == "held-inputs")
            ConfigStoreTestAccess::run(main, [](auto &w) { w.holdInputs(false); });
        QTRY_COMPARE_WITH_TIMEOUT(callbacks.size(), callbackIds.size(), 3000);
        QCOMPARE(signalled, invoked);
        QCOMPARE(callbacks, callbackIds);
        const auto raw = ConfigJsonCodec().decode(compat::bytes(file), "main").raw;
        QCOMPARE(raw.value("other").value<ConfigNumber>().token(), QString("3"));
        const auto overrides =
            raw.value("rows").toList()[0].toMap().value("instanceSettings").toMap();
        QVERIFY(!overrides.contains("volume"));
        QCOMPARE(overrides.value("opaque").toMap().value("keep").toBool(), false);
        QCOMPARE(live->value({"volume"}).toInt(), 1);
    }
    void unrelatedGroupDoesNotFailScopedOverlay_data() {
        QTest::addColumn<QString>("operation");
        QTest::addColumn<bool>("stopped");
        for (const auto *operation : {"apply", "reset", "save", "flush"})
            for (bool stopped : {false, true})
                QTest::newRow(qPrintable(QString("%1-stopped-%2").arg(operation).arg(stopped)))
                    << QString::fromLatin1(operation) << stopped;
    }
    void unrelatedGroupDoesNotFailScopedOverlay() {
        QFETCH(QString, operation);
        QFETCH(bool, stopped);
        QTemporaryDir dir;
        const auto file = dir.filePath("main.json");
        compat::put(file, "{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":2,"
                          "\"opaque\":{\"keep\":false}}}],\"other\":0}");
        auto o = mainOptions(file);
        auto block = std::make_shared<std::atomic_bool>(stopped);
        o.fileFault = [block](const QString &phase, const QString &) {
            return phase == "write" && block->load() ? QString("held-group") : QString();
        };
        ConfigStore main(o), base(baseOptions());
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        const auto retained = compat::request(main, [&] {
            return main.retainGroup({"unrelated", {{"other"}}, {{{"other"}, true, 9}}, {}});
        });
        QCOMPARE(retained.status, QString("retained"));
        const auto token = retained.groupToken;
        if (stopped)
            QCOMPARE(compat::request(main, [&] { return main.saveGroup(token); }).error.code,
                     QString("held-group"));
        block->store(false);
        const auto before = main.groupInfo(token);
        const bool live = operation == "save" || operation == "flush";
        auto *editor =
            open(main, selection(main, base.scope({"settings"}),
                                 live ? ConfigOverlayMode::Live : ConfigOverlayMode::Editor));
        if (operation != "reset")
            QVERIFY(editor->setValue({"volume"}, 7).accepted);
        const auto result = compat::request(main, [&] {
            if (operation == "reset")
                return editor->resetOverrides();
            if (operation == "save")
                return editor->save();
            if (operation == "flush")
                return editor->flush();
            return editor->apply();
        });
        QCOMPARE(result.status, QString("saved"));
        QCOMPARE(result.refreshState, QString("current"));
        QVERIFY(result.unresolvedGroups.isEmpty());
        QVERIFY(result.excludedGroups.contains(token));
        QCOMPARE(main.groupInfo(token).state, before.state);
        QCOMPARE(main.groupInfo(token).attempts.size(), before.attempts.size());
        if (!live)
            QVERIFY(!editor->dirty());
        QCOMPARE(editor->value({"volume"}).toInt(), operation == "reset" ? 1 : 7);
        const auto raw = ConfigJsonCodec().decode(compat::bytes(file), "main").raw;
        QCOMPARE(raw.value("other").value<ConfigNumber>().token(), QString("0"));
        const auto row = raw.value("rows").toList().first().toMap();
        if (operation == "reset")
            QVERIFY(!row.contains("instanceSettings"));
        else {
            const auto overrides = row.value("instanceSettings").toMap();
            QCOMPARE(overrides.value("volume").value<ConfigNumber>().token(), QString("7"));
            QVERIFY(overrides.value("opaque").toMap().contains("keep"));
        }
        QCOMPARE(compat::request(main, [&] { return main.save(); }).error.code,
                 QString("unresolved-group"));
        QCOMPARE(compat::request(
                     main, [&] { return stopped ? main.retryGroup(token) : main.saveGroup(token); })
                     .status,
                 QString("saved"));
        QCOMPARE(compat::request(main, [&] { return main.releaseGroup(token); }).status,
                 QString("released"));
    }
    void readFailureDoesNotRetireSelections_data() {
        QTest::addColumn<int>("mode");
        QTest::addColumn<bool>("write");
        QTest::addColumn<bool>("preview");
        QTest::addColumn<bool>("ownerFirst");
        QTest::addColumn<bool>("readOwner");
        QTest::addColumn<bool>("injected");
        QTest::addColumn<bool>("newer");
        for (auto mode : {ConfigOverlayMode::View, ConfigOverlayMode::Live})
            for (bool write : {false, true}) {
                if (write && mode == ConfigOverlayMode::View)
                    continue;
                for (bool preview : {false, true})
                    for (bool ownerFirst : {false, true})
                        for (bool readOwner : {false, true})
                            for (bool injected : {false, true})
                                for (bool newer : {false, true}) {
                                    if (newer && !write)
                                        continue;
                                    QTest::newRow(
                                        qPrintable(QString("%1-write-%2-preview-%3-ownerFirst-%4-"
                                                           "readOwner-%5-io-%6-newer-%7")
                                                       .arg(int(mode))
                                                       .arg(write)
                                                       .arg(preview)
                                                       .arg(ownerFirst)
                                                       .arg(readOwner)
                                                       .arg(injected)
                                                       .arg(newer)))
                                        << int(mode) << write << preview << ownerFirst << readOwner
                                        << injected << newer;
                                }
            }
    }
    void readFailureDoesNotRetireSelections() {
        QFETCH(int, mode);
        QFETCH(bool, write);
        QFETCH(bool, preview);
        QFETCH(bool, ownerFirst);
        QFETCH(bool, readOwner);
        QFETCH(bool, injected);
        QFETCH(bool, newer);
        QTemporaryDir dir;
        const auto file = dir.filePath("base.json");
        const auto ownerFile = dir.filePath("main.json");
        compat::put(file, "{\"volume\":1,\"object\":{\"a\":1,\"b\":2}}");
        compat::put(ownerFile, "{\"rows\":[{\"id\":\"x\",\"sibling\":false}]}");
        auto entered = std::make_shared<QSemaphore>();
        auto release = std::make_shared<QSemaphore>();
        auto armed = std::make_shared<std::atomic_bool>(false);
        const auto fault = [=](const QString &phase, const QString &) {
            if (phase == "read-validate" && armed->exchange(false)) {
                entered->release();
                if (!release->tryAcquire(1, 10000))
                    return QString("fixture-timeout");
                if (injected)
                    return QString("read-failed");
            }
            return QString();
        };
        auto baseConfig = baseOptions(file), mainConfig = mainOptions(ownerFile);
        (readOwner ? mainConfig : baseConfig).fileFault = fault;
        std::unique_ptr<ConfigStore> main, base;
        if (ownerFirst)
            main = std::make_unique<ConfigStore>(mainConfig);
        base = std::make_unique<ConfigStore>(baseConfig);
        if (!main)
            main = std::make_unique<ConfigStore>(mainConfig);
        QTRY_COMPARE(base->status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main->status(), ConfigStore::Status::Ready);
        auto *draft = preview ? base->draft({{"settings"}}) : nullptr;
        auto *scope = draft ? draft->previewScope({"settings"}) : base->scope({"settings"});
        auto *handle = open(*main, selection(*main, scope, ConfigOverlayMode(mode)));
        auto observations = std::make_shared<QList<QVariantMap>>();
        QObject observer;
        const auto observe = [handle, observations] {
            observations->append({{"volume", handle->value({"volume"})},
                                  {"object", handle->value({"object"})},
                                  {"error", handle->error()}});
        };
        connect(handle, &ConfigOverlayEditor::valuesChanged, &observer, observe);
        connect(handle, &ConfigOverlayEditor::stateChanged, &observer, observe);
        QSignalSpy errors(readOwner ? main.get() : base.get(), &ConfigStore::sourceError);
        const auto unblock = qScopeGuard([release] { release->release(); });
        armed->store(true);
        quint64 request = 0;
        if (write) {
            const auto input = handle->setValue({"volume"}, 9);
            QVERIFY(input.accepted);
            request = input.requestId;
        } else
            ConfigStoreTestAccess::run(
                *main, [id = handle->editorId()](auto &w) { w.overlayChanged(id); });
        QVERIFY(entered->tryAcquire(1, 5000));
        if (newer)
            QVERIFY(handle->setValue({"volume"}, 11).accepted);
        const auto replace = [](const QString &path, const QByteArray &bytes) {
            QSaveFile foreign(path);
            if (!foreign.open(QIODevice::WriteOnly) || foreign.write(bytes) != bytes.size() ||
                !foreign.commit())
                qFatal("fixture replace");
        };
        if (readOwner)
            replace(ownerFile, "{\"rows\":[{\"id\":\"x\",\"sibling\":true}]}");
        replace(file, "{\"volume\":6,\"object\":{\"a\":6,\"b\":7}}");
        release->release();
        if (write) {
            const auto refused = compat::request(*main, [&] { return request; });
            QCOMPARE(refused.status, QString("failed"));
            QCOMPARE(refused.error.code, QString("overlay-conflict"));
            const auto settled = handle->value({"volume"}).toInt();
            if (newer)
                QCOMPARE(settled, 11);
            else
                QVERIFY(settled == 1 ||
                        settled == 6); // A newer accepted refresh may already arrive.
        }
        QTRY_VERIFY(!errors.isEmpty());
        QCOMPARE(errors[0][0].value<ConfigError>().code,
                 injected ? QString("read-failed") : QString("concurrent-read"));
        QCOMPARE(compat::request(*main, [&] { return main->reload(); }).status,
                 QString("reloaded"));
        QCOMPARE(compat::request(*base, [&] { return base->reload(); }).status,
                 QString("reloaded"));
        QCOMPARE(base->value({"settings", "volume"}).toInt(), 6);
        QTRY_COMPARE(handle->value({"volume"}).toInt(), newer ? 11 : 6);
        QVERIFY(handle->ready());
        QVERIFY(handle->error().isEmpty());
        QCOMPARE(handle->value({"object"}).toMap().value("a").toInt(), 6);
        QCOMPARE(handle->value({"object"}).toMap().value("b").toInt(), 7);
        const auto overrides =
            main->value({"rows"}).toList()[0].toMap().value("instanceSettings").toMap();
        if (newer) {
            QCOMPARE(overrides.value("volume").toInt(), 11);
            QCOMPARE(compat::request(*main, [&] { return handle->save(); }).status,
                     QString("saved"));
        } else
            QVERIFY(!overrides.contains("volume"));
        QVERIFY(!observations->isEmpty());
        for (const auto &observation : *observations) {
            QVERIFY(observation.value("error").toString().isEmpty());
            if (observation.value("volume").toInt() == 6) {
                QCOMPARE(observation.value("object").toMap().value("a").toInt(), 6);
                QCOMPARE(observation.value("object").toMap().value("b").toInt(), 7);
            }
            if (observation.value("object").toMap().value("a").toInt() == 6) {
                QCOMPARE(observation.value("object").toMap().value("b").toInt(), 7);
                QVERIFY(observation.value("volume").toInt() == 6 ||
                        (newer && observation.value("volume").toInt() == 11));
            }
        }
    }
    void scopeClosureStillRetiresAfterReadFailure() {
        QTemporaryDir dir;
        const auto file = dir.filePath("base.json");
        compat::put(file, "{\"volume\":1}");
        auto entered = std::make_shared<QSemaphore>();
        auto release = std::make_shared<QSemaphore>();
        auto armed = std::make_shared<std::atomic_bool>(false);
        auto options = baseOptions(file);
        options.fileFault = [=](const QString &phase, const QString &) {
            if (phase == "read-validate" && armed->exchange(false)) {
                entered->release();
                if (!release->tryAcquire(1, 10000))
                    return QString("fixture-timeout");
            }
            return QString();
        };
        ConfigStore base(options), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *scope = base.scope({"settings"});
        auto *handle = open(main, selection(main, scope, ConfigOverlayMode::Live));
        const auto unblock = qScopeGuard([release] { release->release(); });
        armed->store(true);
        ConfigStoreTestAccess::run(main,
                                   [id = handle->editorId()](auto &w) { w.overlayChanged(id); });
        QVERIFY(entered->tryAcquire(1, 5000));
        scope->detach();
        QSaveFile foreign(file);
        QVERIFY(foreign.open(QIODevice::WriteOnly));
        QVERIFY(foreign.write("{\"volume\":6}") > 0);
        QVERIFY(foreign.commit());
        release->release();
        QTRY_COMPARE(handle->status(), ConfigOverlayEditor::Status::Error);
        QCOMPARE(handle->error(), QString("overlay-owner"));
        QCOMPARE(compat::request(base, [&] { return base.reload(); }).status, QString("reloaded"));
        QVERIFY(!handle->setValue({"volume"}, 9).accepted);
        QCOMPARE(handle->error(), QString("overlay-owner"));
    }
    void groupPreflightWaitsForWholeSourceLease() {
        QTemporaryDir dir;
        const auto file = dir.filePath("main.json");
        compat::put(file, "{\"rows\":[{\"id\":\"x\",\"sibling\":false}],\"other\":0}");
        ConfigStore main(mainOptions(file)), base(baseOptions());
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        auto *live = open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
        auto *draft = main.draft({{"other"}});
        QVERIFY(draft->setValue({"other"}, 2).accepted);
        ConfigStoreTestAccess::run(base, [](auto &w) { w.holdOverlayLeases(true); });
        QVERIFY(live->setValue({"volume"}, 3).accepted);
        QTRY_COMPARE(held(base), 1);
        const QByteArray foreign = "{\"rows\":[{\"id\":\"x\",\"sibling\":true}],\"other\":0}";
        compat::put(file, foreign);
        const auto applied = draft->apply();
        auto marker = std::make_shared<std::atomic_bool>(false);
        ConfigStoreTestAccess::run(main, [marker](auto &) { marker->store(true); });
        QTRY_VERIFY(marker->load());
        ConfigStoreTestAccess::run(base, [](auto &w) { w.holdOverlayLeases(false); });
        const auto result = compat::request(main, [&] { return applied; });
        QCOMPARE(result.error.code, QString("path-conflict"));
        QCOMPARE(compat::bytes(file), foreign);
        ConfigStore reopened(mainOptions(file));
        QTRY_COMPARE(reopened.status(), ConfigStore::Status::Ready);
        QVERIFY(reopened.value({"rows"}).toList()[0].toMap().value("sibling").toBool());
    }
    void queuedLiveWritesStayTerminalAfterReplacement() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *live = open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
        ConfigStoreTestAccess::run(main, [](auto &w) {
            w.holdInputs(true);
            w.holdReplies(true);
        });
        QVERIFY(main.setUser({"rows"}, QVariantList{}).accepted);
        QVERIFY(live->setValue({"volume"}, 3).accepted);
        const QVariantList replacement{QVariantMap{{"id", "x"}, {"sibling", true}}};
        QVERIFY(main.setUser({"rows"}, replacement).accepted);
        const auto later = live->setValue({"volume"}, 4);
        QVERIFY(later.accepted);
        ConfigStoreTestAccess::run(main, [](auto &w) {
            w.holdInputs(false);
            w.holdReplies(false);
        });
        const auto result = compat::request(main, [&] { return later.requestId; });
        QCOMPARE(result.status, QString("failed"));
        QCOMPARE(result.error.code, QString("overlay-identity"));
        QCOMPARE(main.value({"rows"}).toList(), replacement);
        QTRY_COMPARE(live->status(), ConfigOverlayEditor::Status::Error);
        auto *fresh =
            open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
        QVERIFY(fresh->setValue({"volume"}, 5).accepted);
        QCOMPARE(compat::request(main, [&] { return fresh->save(); }).status, QString("saved"));
        QCOMPARE(fresh->value({"volume"}).toInt(), 5);
    }
    void unrelatedPublicationsDoNotNotifyOverlays_data() {
        QTest::addColumn<int>("mode");
        for (int mode = 0; mode < 3; ++mode)
            QTest::newRow(qPrintable(QString::number(mode))) << mode;
    }
    void unrelatedPublicationsDoNotNotifyOverlays() {
        QFETCH(int, mode);
        auto o = mainOptions();
        const auto rows = *o.schema.descriptor({"rows"});
        o.schema =
            ConfigSchema(D::group({{"placements", D::group({{"rows", rows}})},
                                   {"other", D::group({{"n", D::leaf(T::SafeInteger, 0)}})}}));
        o.layers[0].sources[0].prefix = {"placements"};
        o.layers[0].sources.append(ConfigSource{"other", {"other"}, {}});
        ConfigStore base(baseOptions()), main(o);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto selected = selection(main, base.scope({"settings"}), ConfigOverlayMode(mode));
        selected.ownerPath = {"placements", "rows"};
        selected.ownerGeneration = main.info(selected.ownerPath).publicationGeneration;
        auto *editor = open(main, selected);
        QCOMPARE(compat::request(main, [&] { return main.flush(); }).status,
                 QString("nothing_to_save"));
        QSignalSpy state(editor, &ConfigOverlayEditor::stateChanged);
        QSignalSpy values(editor, &ConfigOverlayEditor::valuesChanged);
        int preparations = 0;
        QObject preparationObserver;
        ConfigStoreTestAccess::observeOverlayPreparation(*editor, &preparationObserver,
                                                         [&](const auto &) { ++preparations; });
        auto packets = std::make_shared<std::atomic_int>(0);
        bool watching = false;
        const auto id = editor->editorId();
        ConfigStoreTestAccess::run(
            main,
            [id, packets](auto &worker) {
                QObject::connect(
                    &worker, &ConfigWorker::packetReady, &worker,
                    [id, packets](const ConfigWorkerPacket &packet) {
                        for (const auto &presentation : packet.overlays)
                            if (presentation.editorId == id)
                                ++*packets;
                    },
                    Qt::DirectConnection);
            },
            this, [&] { watching = true; });
        QTRY_VERIFY(watching);
        for (int n = 1; n <= 3; ++n) {
            QCOMPARE(
                compat::request(main, [&] { return main.setUser({"other", "n"}, n).requestId; })
                    .status,
                QString("accepted"));
            QCOMPARE(compat::request(main, [&] { return main.save(); }).status, QString("saved"));
            QCOMPARE(
                compat::request(base, [&] { return base.setUser({"extra", "n"}, n).requestId; })
                    .status,
                QString("accepted"));
        }
        QCOMPARE(packets->load(), 0);
        QCOMPARE(state.size(), 0);
        QCOMPARE(values.size(), 0);
        QCOMPARE(preparations, 0);
        ConfigWorkerPacket duplicate;
        ConfigOverlayPresentation same;
        same.editorId = id;
        same.placementToken = editor->placementToken();
        same.dirtyKnown = ConfigOverlayMode(mode) == ConfigOverlayMode::Live;
        same.dirty = editor->dirty();
        duplicate.overlays.append(same);
        ConfigStoreTestAccess::inject(main, duplicate);
        QCOMPARE(state.size(), 0);
        QCOMPARE(values.size(), 0);
        QCOMPARE(preparations, 0);
        same.refreshed = true;
        for (const auto &path : editor->schema().leaves()) {
            same.values[path] = editor->value(path);
            same.baseValues[path] = base.value(ConfigPath{"settings"} + path);
        }
        duplicate.overlays = {same};
        ConfigStoreTestAccess::inject(main, duplicate);
        QCOMPARE(state.size(), 0);
        QCOMPARE(values.size(), 0);
        QCOMPARE(preparations, 0);
        if (ConfigOverlayMode(mode) != ConfigOverlayMode::View) {
            const auto local = editor->setValue({"volume"}, 7);
            QVERIFY(local.accepted);
            QVERIFY(editor->dirty());
            QVERIFY(state.size() > 0 && values.size() > 0);
            if (ConfigOverlayMode(mode) == ConfigOverlayMode::Live) {
                QCOMPARE(compat::request(main, [&] { return local.requestId; }).status,
                         QString("accepted"));
                QCOMPARE(compat::request(main, [&] { return editor->save(); }).status,
                         QString("saved"));
                QTRY_VERIFY(!editor->dirty());
            } else {
                QCOMPARE(compat::request(main, [&] { return editor->apply(); }).status,
                         QString("saved"));
                QVERIFY(!editor->dirty());
            }
        }
        state.clear();
        values.clear();
        QCOMPARE(compat::request(base,
                                 [&] {
                                     return base
                                         .setUser({"settings", "object"},
                                                  QVariantMap{{"a", 9}, {"b", 2}})
                                         .requestId;
                                 })
                     .status,
                 QString("accepted"));
        if (ConfigOverlayMode(mode) == ConfigOverlayMode::Editor)
            QTRY_VERIFY(editor->conflicted());
        else {
            QTRY_COMPARE(editor->value({"object"}).toMap()["a"].toInt(), 9);
            QVERIFY(values.size() > 0);
            QCOMPARE(values.last()[0].value<QList<ConfigPath>>(), QList<ConfigPath>{{"object"}});
        }
        QVERIFY(state.size() > 0);
        const auto token = editor->placementToken();
        state.clear();
        auto replacement = main.value(selected.ownerPath).toList();
        auto row = replacement[0].toMap();
        row["id"] = QString("replaced");
        replacement[0] = row;
        QCOMPARE(compat::request(
                     main, [&] { return main.setUser(selected.ownerPath, replacement).requestId; })
                     .status,
                 QString("accepted"));
        QTRY_VERIFY(editor->placementToken() != token);
        QVERIFY(state.size() > 0);
        state.clear();
        editor->detach();
        QCOMPARE(state.size(), 1);
        QCOMPARE(editor->status(), ConfigOverlayEditor::Status::Closed);
    }
    void operationModeErrors_data() {
        QTest::addColumn<int>("mode");
        QTest::addColumn<QString>("operation");
        for (int mode = 0; mode < 3; ++mode)
            for (const auto *operation : {"apply", "reset", "discard", "save", "flush"}) {
                const bool liveOperation =
                    QString(operation) == "save" || QString(operation) == "flush";
                if ((mode == 1 && !liveOperation) || (mode == 2 && liveOperation))
                    continue;
                QTest::newRow(qPrintable(QString("%1-%2").arg(mode).arg(operation)))
                    << mode << QString(operation);
            }
    }
    void operationModeErrors() {
        QFETCH(int, mode);
        QFETCH(QString, operation);
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor =
            open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode(mode)));
        QSignalSpy state(editor, &ConfigOverlayEditor::stateChanged);
        int preparations = 0;
        QObject preparationObserver;
        ConfigStoreTestAccess::observeOverlayPreparation(*editor, &preparationObserver,
                                                         [&](const auto &) { ++preparations; });
        const auto before = main.info({"rows"});
        const auto inputs = main.inputs().size();
        const auto result = compat::request(main, [&] {
            if (operation == "apply")
                return editor->apply();
            if (operation == "reset")
                return editor->resetOverrides();
            if (operation == "discard")
                return editor->discard();
            if (operation == "save")
                return editor->save();
            return editor->flush();
        });
        QCOMPARE(result.status, QString("failed"));
        QCOMPARE(result.error.code,
                 mode == 0 ? QString("overlay-readonly") : QString("overlay-mode"));
        QCOMPARE(main.inputs().size(), inputs);
        QCOMPARE(main.info({"rows"}).intentRevision, before.intentRevision);
        QCOMPARE(main.info({"rows"}).pathGeneration, before.pathGeneration);
        QVERIFY(!editor->busy() && !editor->conflicted() && !editor->dirty());
        QCOMPARE(state.size(), 0);
        QCOMPARE(preparations, 0);
    }
    void generationContinuationAcrossOwnSave_data() {
        QTest::addColumn<QString>("operation");
        QTest::addColumn<QString>("change");
        for (const auto *operation : {"open", "apply"})
            for (const auto *change : {"none", "owner-foreign", "owner-equal-foreign",
                                       "owner-local", "metadata", "base-foreign"}) {
                if (QString(operation) == "open" && QString(change) == "base-foreign")
                    continue; // Open captures its current base, not a prior base fence.
                QTest::newRow(qPrintable(QString("%1-%2").arg(operation, change)))
                    << QString::fromLatin1(operation) << QString::fromLatin1(change);
            }
    }
    void generationContinuationAcrossOwnSave() {
        QFETCH(QString, operation);
        QFETCH(QString, change);
        QTemporaryDir dir;
        const auto mainFile = dir.filePath("main.json"), baseFile = dir.filePath("base.json");
        compat::put(mainFile, "{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":2}}],"
                              "\"wide\":18446744073709551615}");
        compat::put(baseFile, "{\"volume\":1}");
        auto o = mainOptions(mainFile);
        o.recordListPolicies = {{"rows", {"rows"}, {}, "id"}};
        ConfigStore base(baseOptions(baseFile)), main(o);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        QCOMPARE(compat::request(
                     main, [&] { return main.setUser({"rows"}, main.value({"rows"})).requestId; })
                     .status,
                 QString("accepted"));
        QCOMPARE(
            compat::request(base, [&] { return base.setUser({"settings", "volume"}, 1).requestId; })
                .status,
            QString("accepted"));
        const auto selected = selection(main, base.scope({"settings"}));
        auto *editor = operation == "apply" ? open(main, selected) : nullptr;
        if (editor)
            QVERIFY(editor->setValue({"volume"}, 7).accepted);
        QCOMPARE(compat::request(main, [&] { return main.save(); }).status, QString("saved"));
        QCOMPARE(compat::request(base, [&] { return base.save(); }).status, QString("saved"));
        QCOMPARE(main.info({"rows"}).publicationGeneration, selected.ownerGeneration);
        if (change == "owner-foreign" || change == "owner-equal-foreign") {
            compat::put(mainFile,
                        change == "owner-equal-foreign"
                            ? compat::bytes(mainFile)
                            : QByteArray("{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{"
                                         "\"volume\":4}}],\"wide\":18446744073709551615}"));
            QCOMPARE(compat::request(main, [&] { return main.reload(); }).status,
                     QString("reloaded"));
        } else if (change == "owner-local")
            compat::request(main,
                            [&] { return main.setUser({"rows"}, main.value({"rows"})).requestId; });
        else if (change == "metadata")
            QCOMPARE(compat::request(main, [&] { return main.updateRecordListPolicy("rows", {}); })
                         .status,
                     QString("projected"));
        else if (change == "base-foreign")
            compat::put(baseFile, "{\"volume\":3}"); // Apply's preflight must discover it.
        const auto result = compat::request(
            main, [&] { return editor ? editor->apply() : main.openOverlay(selected); });
        if (change != "none") {
            QCOMPARE(result.error.code, QString("overlay-conflict"));
            if (editor)
                QVERIFY(editor->dirty() && editor->conflicted());
        } else {
            QCOMPARE(result.status, editor ? QString("saved") : QString("opened"));
            if (editor) {
                QCOMPARE(result.refreshState, QString("current"));
                QCOMPARE(editor->value({"volume"}).toInt(), 7);
                const auto rows = ConfigJsonCodec()
                                      .decode(compat::bytes(mainFile), "main")
                                      .raw.value("rows")
                                      .toList();
                QCOMPARE(
                    D::leaf(T::SafeInteger, 0)
                        .validate(
                            rows.first().toMap().value("instanceSettings").toMap().value("volume"))
                        .value.toInt(),
                    7);
            }
        }
        QCOMPARE(ConfigJsonCodec()
                     .decode(compat::bytes(mainFile), "main")
                     .raw.value("wide")
                     .value<ConfigNumber>()
                     .token(),
                 QString("18446744073709551615"));
    }
    void nativeNumericDestinationLifecycle_data() {
        QTest::addColumn<int>("mode");
        for (int mode = 0; mode < 3; ++mode)
            QTest::newRow(qPrintable(QString::number(mode))) << mode;
    }
    void nativeNumericDestinationLifecycle() {
        QFETCH(int, mode);
        auto b = baseOptions();
        auto object = D::leaf(T::Record, QVariantMap{{"n", 1.0}});
        object.fields = {{"n", D::leaf(T::Real, 0.0)}};
        b.schema = ConfigSchema(D::group(
            {{"settings", D::group({{"threshold", D::leaf(T::Real, 10.0)},
                                    {"object", object},
                                    {"numbers", D::list(D::leaf(T::Real, 0.0), {1.0})}})}}));
        b.layers[0].sources.removeLast();
        ConfigStore base(b), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        const auto rows = [](int n) {
            return QVariantList{QVariantMap{
                {"id", "x"},
                {"instanceSettings",
                 QVariantMap{{"threshold", n},
                             {"object", QVariantMap{{"n", n}}},
                             {"numbers", QVariantList{n}},
                             {"wide", decodeJsonValue("18446744073709551615").value}}}}};
        };
        QCOMPARE(compat::request(main, [&] { return main.setUser({"rows"}, rows(17)).requestId; })
                     .status,
                 QString("accepted"));
        auto *editor =
            open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode(mode)));
        QCOMPARE(editor->value({"threshold"}).metaType().id(), QMetaType::Double);
        QCOMPARE(editor->value({"threshold"}).toDouble(), 17.0);
        QCOMPARE(editor->value({"object"}).toMap().value("n").toDouble(), 17.0);
        QCOMPARE(editor->value({"numbers"}).toList().first().metaType().id(), QMetaType::Double);
        if (ConfigOverlayMode(mode) == ConfigOverlayMode::Editor) {
            QVERIFY(editor->setValue({"threshold"}, 18).accepted);
            QVERIFY(editor->setValue({"object"}, QVariantMap{{"n", 18u}}).accepted);
            QCOMPARE(compat::request(main, [&] { return editor->apply(); }).status,
                     QString("saved"));
            QCOMPARE(editor->value({"threshold"}).toDouble(), 18.0);
        } else {
            QCOMPARE(
                compat::request(main, [&] { return main.setUser({"rows"}, rows(19)).requestId; })
                    .status,
                QString("accepted"));
            QTRY_COMPARE(editor->value({"threshold"}).toDouble(), 19.0);
            QTRY_COMPARE(editor->value({"object"}).toMap().value("n").toDouble(), 19.0);
            if (ConfigOverlayMode(mode) == ConfigOverlayMode::Live) {
                QCOMPARE(compat::request(
                             main, [&] { return editor->setValue({"threshold"}, 20).requestId; })
                             .status,
                         QString("accepted"));
                QCOMPARE(editor->value({"threshold"}).toDouble(), 20.0);
            }
        }
        if (ConfigOverlayMode(mode) != ConfigOverlayMode::View)
            QVERIFY(!editor->setValue({"threshold"}, QString("17")).accepted);
        const auto raw =
            main.value({"rows"}).toList().first().toMap().value("instanceSettings").toMap();
        QCOMPARE(raw.value("wide").value<ConfigNumber>().token(), QString("18446744073709551615"));
    }
    void admittedFrozenApplyRetry_data() {
        QTest::addColumn<QString>("phase");
        QTest::addColumn<bool>("reset");
        for (const auto *phase : {"stage", "write", "rename", "readback"})
            for (bool reset : {false, true})
                QTest::newRow(qPrintable(QString("%1-reset-%2").arg(phase).arg(reset)))
                    << QString::fromLatin1(phase) << reset;
    }
    void admittedFrozenApplyRetry() {
        QFETCH(QString, phase);
        QFETCH(bool, reset);
        QTemporaryDir dir;
        const auto file = dir.filePath("main.json");
        compat::put(file, "{\"rows\":[{\"id\":\"x\",\"opaqueRow\":true,\"instanceSettings\":{"
                          "\"volume\":2,\"opaque\":{\"keep\":true}}}],\"opaqueRoot\":true}");
        auto o = mainOptions(file);
        auto once = std::make_shared<std::atomic_bool>(true);
        o.fileFault = [once, phase](const QString &step, const QString &) {
            return step == phase && once->exchange(false) ? QString("apply-io-fault") : QString();
        };
        ConfigStore base(baseOptions()), main(o);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        if (!reset)
            QVERIFY(editor->setValue({"volume"}, 9).accepted);
        const auto first = compat::request(
            main, [&] { return reset ? editor->resetOverrides() : editor->apply(); });
        QCOMPARE(first.status, QString("failed"));
        QVERIFY(editor->dirty());
        const auto count = main.inputs().size();
        const auto accepted = main.info({"rows"});
        const auto retry = compat::request(
            main, [&] { return reset ? editor->resetOverrides() : editor->apply(); });
        QCOMPARE(retry.status, QString("saved"));
        QCOMPARE(retry.refreshState, QString("current"));
        QCOMPARE(main.inputs().size(), count);
        QCOMPARE(main.info({"rows"}).intentRevision, accepted.intentRevision);
        QCOMPARE(main.info({"rows"}).pathGeneration, accepted.pathGeneration);
        QVERIFY(!editor->dirty() && !editor->conflicted());
        const auto raw = ConfigJsonCodec().decode(compat::bytes(file), "main").raw;
        QVERIFY(raw.value("opaqueRoot").toBool());
        const auto row = raw.value("rows").toList().first().toMap();
        QVERIFY(row.value("opaqueRow").toBool());
        const auto overrides = row.value("instanceSettings").toMap();
        if (reset)
            QVERIFY(!row.contains("instanceSettings"));
        else {
            QCOMPARE(D::leaf(T::SafeInteger, 0).validate(overrides.value("volume")).value.toInt(),
                     9);
            QVERIFY(overrides.value("opaque").toMap().value("keep").toBool());
        }
        ConfigStore reopened(o);
        QTRY_COMPARE(reopened.status(), ConfigStore::Status::Ready);
        QCOMPARE(open(reopened, selection(reopened, base.scope({"settings"})))
                     ->value({"volume"})
                     .toInt(),
                 reset ? 1 : 9);
    }
    void frozenRetryCompetingChanges_data() {
        QTest::addColumn<QString>("change");
        for (const auto *change : {"foreign-owner", "local-owner-equal", "base-equal",
                                   "new-editor-edit", "rejected-new-edit", "discard-then-edit"})
            QTest::newRow(change) << QString::fromLatin1(change);
    }
    void frozenRetryCompetingChanges() {
        QFETCH(QString, change);
        QTemporaryDir dir;
        const auto file = dir.filePath("main.json");
        compat::put(
            file,
            "{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":2,\"opaque\":true}}]}");
        auto o = mainOptions(file);
        auto deny = std::make_shared<std::atomic_bool>(change == "rejected-new-edit");
        o.admission = [deny](const ConfigInput &input) {
            const auto rows = input.value.toList();
            const auto settings = rows.isEmpty()
                                      ? QVariantMap{}
                                      : rows.first().toMap().value("instanceSettings").toMap();
            return *deny && settings.value("volume").toInt() == 10 ? QString("policy") : QString();
        };
        auto once = std::make_shared<std::atomic_bool>(true);
        o.fileFault = [once](const QString &phase, const QString &) {
            return phase == "write" && once->exchange(false) ? QString("once") : QString();
        };
        ConfigStore base(baseOptions()), main(o);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 9).accepted);
        QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                 QString("once"));
        const auto before = main.info({"rows"}).intentRevision;
        if (change == "foreign-owner")
            compat::put(
                file,
                "{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":4,\"opaque\":true}}]}");
        else if (change == "local-owner-equal")
            compat::request(main,
                            [&] { return main.setUser({"rows"}, main.value({"rows"})).requestId; });
        else if (change == "base-equal")
            compat::request(base,
                            [&] { return base.setUser({"settings", "volume"}, 1).requestId; });
        else if (change == "discard-then-edit") {
            QCOMPARE(compat::request(main, [&] { return editor->discard(); }).status,
                     QString("discarded"));
            QVERIFY(!editor->dirty());
            QVERIFY(editor->setValue({"volume"}, 10).accepted);
        } else
            QVERIFY(editor->setValue({"volume"}, 10).accepted);
        if (change == "rejected-new-edit") {
            QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                     QString("policy"));
            QVERIFY(editor->dirty() && !editor->conflicted());
            *deny = false;
        }
        const auto retry = compat::request(main, [&] { return editor->apply(); });
        if (change == "new-editor-edit" || change == "rejected-new-edit" ||
            change == "discard-then-edit") {
            QCOMPARE(retry.status, QString("saved"));
            QCOMPARE(retry.refreshState, QString("current"));
            QCOMPARE(main.info({"rows"}).intentRevision, before + 1);
            QVERIFY(!editor->dirty() && !editor->conflicted());
            QCOMPARE(editor->value({"volume"}).toInt(), 10);
        } else {
            QCOMPARE(retry.error.code, QString("overlay-conflict"));
            QVERIFY(editor->dirty() && editor->conflicted());
        }
    }
    void placementTokensTrackObservableRawMapping() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        QVariantList rows{QVariantMap{{"id", "x"}, {"label", "a"}},
                          QVariantMap{{"id", "x"}, {"label", "b"}}};
        compat::request(main, [&] { return main.setUser({"rows"}, rows).requestId; });
        QList<ConfigOverlayEditor *> overlays;
        for (auto mode :
             {ConfigOverlayMode::View, ConfigOverlayMode::Live, ConfigOverlayMode::Editor})
            overlays.append(open(main, selection(main, base.scope({"settings"}), mode)));
        auto tokens = [&] {
            QStringList result;
            for (auto *handle : overlays)
                result.append(handle->placementToken());
            return result;
        };
        auto previous = tokens();
        for (const auto &token : previous)
            QVERIFY(!token.isEmpty());
        auto publish = [&] {
            QCOMPARE(compat::request(main, [&] { return main.setUser({"rows"}, rows).requestId; })
                         .status,
                     QString("accepted"));
        };
        auto record = rows[0].toMap();
        record["instanceSettings"] = QVariantMap{{"volume", 9}};
        rows[0] = record;
        publish();
        QCOMPARE(tokens(), previous); // Same row, override edit.
        record["label"] = "member-edited";
        rows[0] = record;
        publish();
        QCOMPARE(tokens(), previous); // Other members are not identity.
        rows[0] = QVariantMap{{"id", "x"}, {"label", "indistinguishable-replacement"}};
        publish();
        QCOMPARE(tokens(), previous); // Whole-row assignment is indistinguishable from an edit.
        rows[1] = rows[0];
        publish();
        QCOMPARE(tokens(), previous);
        rows.swapItemsAt(0, 1);
        publish();
        QCOMPARE(tokens(), previous); // Byte-identical rows have no observable reorder identity.
        rows[1] = QVariantMap{{"id", "x"}, {"label", "b"}};
        publish();
        QCOMPARE(tokens(), previous);
        rows.swapItemsAt(0, 1);
        publish();
        auto changed = tokens();
        for (qsizetype i = 0; i < changed.size(); ++i)
            QVERIFY(changed[i] != previous[i]);
        previous = changed;
        rows.prepend(QVariantMap{{"id", "x"}, {"label", "newly-inserted"}});
        publish();
        changed = tokens();
        for (qsizetype i = 0; i < changed.size(); ++i)
            QVERIFY(changed[i] != previous[i]);
        previous = changed;
        rows.removeFirst();
        publish();
        changed = tokens();
        for (qsizetype i = 0; i < changed.size(); ++i)
            QVERIFY(changed[i] != previous[i]);
        previous = changed;
        record = rows[0].toMap();
        record["id"] = "replacement";
        rows[0] = record;
        publish();
        changed = tokens();
        for (qsizetype i = 0; i < changed.size(); ++i)
            QVERIFY(changed[i] != previous[i]);
        previous = changed;
        rows.clear();
        publish();
        changed = tokens();
        for (qsizetype i = 0; i < changed.size(); ++i)
            QVERIFY(changed[i] != previous[i]);
        previous = changed;
        publish();
        QCOMPARE(tokens(), previous); // Repeated absent placement is not movement.
        QCOMPARE(compat::request(main, [&] { return main.save(); }).status, QString("saved"));
        QCOMPARE(tokens(), previous);
    }
    void placementTokensTrackUntaggedRawMapping_data() {
        QTest::addColumn<bool>("keyed");
        QTest::addColumn<bool>("nested");
        QTest::addColumn<bool>("duplicateMember");
        for (bool keyed : {false, true})
            for (bool nested : {false, true})
                for (bool duplicateMember : {false, true})
                    QTest::newRow(qPrintable(QString("keyed-%1-nested-%2-duplicate-%3")
                                                 .arg(keyed)
                                                 .arg(nested)
                                                 .arg(duplicateMember)))
                        << keyed << nested << duplicateMember;
    }
    void placementTokensTrackUntaggedRawMapping() {
        QFETCH(bool, keyed);
        QFETCH(bool, nested);
        QFETCH(bool, duplicateMember);
        auto options = mainOptions();
        const auto row = options.schema.descriptor({"rows"})->element.first();
        auto collection = [keyed](const D &element) {
            auto result = keyed ? D::leaf(T::Map, QVariantMap{}) : D::list(element, {});
            if (keyed)
                result.element = {element};
            return result;
        };
        auto descriptor = collection(row);
        if (nested) {
            auto container =
                D::leaf(T::Record, QVariantMap{{"id", "container"},
                                               {"children", keyed ? QVariant(QVariantMap{})
                                                                  : QVariant(QVariantList{})}});
            container.fields = {{"id", D::leaf(T::String, QString())}, {"children", descriptor}};
            descriptor = collection(container);
        }
        options.schema =
            ConfigSchema(D::group({{"rows", descriptor}, {"other", D::leaf(T::SafeInteger, 0)}}));
        const auto value = [keyed, nested](const QVariantList &rows) {
            QVariant contents = rows;
            if (keyed) {
                QVariantMap map;
                for (qsizetype i = 0; i < rows.size(); ++i)
                    map[QString::number(i)] = rows[i];
                contents = map;
            }
            if (!nested)
                return contents;
            const QVariantMap container{{"id", "container"}, {"children", contents}};
            return keyed ? QVariant(QVariantMap{{"container", container}})
                         : QVariant(QVariantList{container});
        };
        const auto record = [](int volume) {
            return QVariantMap{{"id", "x"}, {"instanceSettings", QVariantMap{{"volume", volume}}}};
        };
        QVariantList rows{record(2), record(3)};
        options.layers[0].sources[0].raw["rows"] = value(rows);
        if (nested && !keyed)
            options.recordListPolicies = {{"containers", {"rows"}, {}, "id"}};
        ConfigStore base(baseOptions()), main(options);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        QList<ConfigOverlayEditor *> overlays;
        for (auto mode :
             {ConfigOverlayMode::View, ConfigOverlayMode::Live, ConfigOverlayMode::Editor}) {
            auto selected = selection(main, base.scope({"settings"}), mode);
            selected.entryPath =
                keyed ? QList<ConfigValueSelector>{{ConfigValueSelector::Kind::Key, "0"}}
                      : QList<ConfigValueSelector>{{ConfigValueSelector::Kind::Index, {}, 0}};
            if (nested) {
                selected.entryPath.prepend({ConfigValueSelector::Kind::Key, "children"});
                selected.entryPath.prepend(
                    keyed ? ConfigValueSelector{ConfigValueSelector::Kind::Key, "container"}
                          : ConfigValueSelector{ConfigValueSelector::Kind::Index, {}, 0});
            }
            overlays.append(open(main, selected));
        }
        const auto tokens = [&] {
            QStringList result;
            for (auto *overlay : overlays)
                result.append(overlay->placementToken());
            return result;
        };
        const auto publish = [&] {
            QCOMPARE(
                compat::request(main, [&] { return main.setUser({"rows"}, value(rows)).requestId; })
                    .status,
                QString("accepted"));
        };
        auto previous = tokens();
        rows.swapItemsAt(0,
                         1); // No tag/label/UUID distinguishes these rows outside their overrides.
        publish();
        for (qsizetype i = 0; i < overlays.size(); ++i)
            QVERIFY(tokens()[i] != previous[i]);
        for (auto *overlay : {overlays[0], overlays[1]})
            QTRY_COMPARE(overlay->value({"volume"}).toInt(), 3);
        previous = tokens();
        rows[0] = record(7);
        publish();
        QCOMPARE(tokens(), previous); // An override edit alone is not movement.
        auto member = rows[0].toMap();
        member["other-member"] = "edited";
        rows[0] = member;
        publish();
        QCOMPARE(tokens(), previous);
        rows[0] = record(2);
        publish();
        QCOMPARE(tokens(), previous);
        rows.swapItemsAt(0, 1); // Both raw rows are now byte-identical.
        publish();
        QCOMPARE(tokens(), previous);
        rows[1] = record(3);
        publish();
        QCOMPARE(tokens(), previous);
        rows.prepend(record(9));
        publish();
        for (qsizetype i = 0; i < overlays.size(); ++i)
            QVERIFY(tokens()[i] != previous[i]);
        previous = tokens();
        rows.removeFirst();
        publish();
        for (qsizetype i = 0; i < overlays.size(); ++i)
            QVERIFY(tokens()[i] != previous[i]);
        previous = tokens();
        rows.append(record(2));
        publish();
        QCOMPARE(tokens(), previous);
        rows[0] = record(3); // A and B both have duplicates, but their multiplicities change.
        publish();
        QCOMPARE(tokens(), previous);
        if (duplicateMember) {
            auto a = record(2), b = record(2);
            a["member"] = "a";
            b["member"] = "b";
            rows = {a, a, b};
            publish();
            previous = tokens();
            rows[0] = b; // An ordinary member edit changes the duplicate counts too.
            publish();
            QCOMPARE(tokens(), previous);
        }
        rows = {record(2), record(3), record(4)};
        publish();
        previous = tokens();
        rows.swapItemsAt(0, 1);
        rows[2] = record(5); // An unrelated row edit cannot hide an observable A/B swap.
        publish();
        for (qsizetype i = 0; i < overlays.size(); ++i)
            QVERIFY(tokens()[i] != previous[i]);
        previous = tokens();
        rows[2] = record(6);
        publish();
        QCOMPARE(tokens(), previous);
        auto a = record(2), b = record(3);
        a["member"] = "a";
        b["member"] = "b";
        rows = {a, b};
        publish();
        previous = tokens();
        rows.swapItemsAt(0, 1);
        a["instanceSettings"] = QVariantMap{{"volume", 9}};
        rows[1] = a; // The existing structural witness survives a moved row's override edit.
        publish();
        for (qsizetype i = 0; i < overlays.size(); ++i)
            QVERIFY(tokens()[i] != previous[i]);
        previous = tokens();
        rows.append(record(2));
        if (nested && !keyed) {
            QVariantMap first{{"id", "container"}, {"children", rows}, {"member", "left"}};
            QVariantMap second = first;
            second["member"] = "right";
            QCOMPARE(
                compat::request(
                    main,
                    [&] { return main.setUser({"rows"}, QVariantList{first, second}).requestId; })
                    .status,
                QString("accepted"));
            previous = tokens();
            ConfigRecordListEditOptions edits;
            edits.generation = main.info({"rows"}).publicationGeneration;
            for (qsizetype index = 0; index < 2; ++index) {
                ConfigRecordListEdit edit;
                edit.op = ConfigRecordListEdit::Op::Set;
                edit.index = index;
                edit.field = "member";
                edit.value = QString(index ? "left" : "right");
                edits.edits.append(edit);
            }
            QCOMPARE(compat::request(main, [&] { return main.editRecordList("containers", edits); })
                         .status,
                     QString("admitted"));
            QCOMPARE(tokens(), previous); // An ancestor's unrelated member is not a child remap.
            rows.swapItemsAt(0, 2);
            edits.generation = main.info({"rows"}).publicationGeneration;
            edits.edits.clear();
            ConfigRecordListEdit replace;
            replace.op = ConfigRecordListEdit::Op::Set;
            replace.index = 0;
            replace.field = "children";
            replace.value = rows;
            edits.edits.append(replace);
            QCOMPARE(compat::request(main, [&] { return main.editRecordList("containers", edits); })
                         .status,
                     QString("admitted"));
            for (qsizetype i = 0; i < overlays.size(); ++i)
                QVERIFY(tokens()[i] != previous[i]); // Replacing a child container can remap it.
        }
    }
    void placementTokensPreserveExplicitMemberBatches_data() {
        QTest::addColumn<bool>("overrides");
        QTest::newRow("overrides") << true;
        QTest::newRow("other-members") << false;
    }
    void placementTokensPreserveExplicitMemberBatches() {
        QFETCH(bool, overrides);
        auto options = mainOptions();
        options.recordListPolicies = {{"rows", {"rows"}, {}, "id"}};
        const auto record = [overrides](int volume) {
            QVariantMap row{{"id", "x"},
                            {"instanceSettings", QVariantMap{{"volume", overrides ? volume : 2}}}};
            if (!overrides)
                row["member"] = QString::number(volume);
            return row;
        };
        options.layers[0].sources[0].raw["rows"] = QVariantList{record(2), record(3)};
        ConfigStore base(baseOptions()), main(options);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        QList<ConfigOverlayEditor *> overlays;
        QStringList previous;
        for (auto mode :
             {ConfigOverlayMode::View, ConfigOverlayMode::Live, ConfigOverlayMode::Editor}) {
            auto *overlay = open(main, selection(main, base.scope({"settings"}), mode));
            overlays.append(overlay);
            previous.append(overlay->placementToken());
        }
        ConfigRecordListEditOptions edits;
        edits.generation = main.info({"rows"}).publicationGeneration;
        for (qsizetype index = 0; index < 2; ++index) {
            ConfigRecordListEdit edit;
            edit.op = ConfigRecordListEdit::Op::Set;
            edit.index = index;
            edit.field = overrides ? "instanceSettings" : "member";
            edit.value = overrides ? QVariant(QVariantMap{{"volume", index ? 2 : 3}})
                                   : QVariant(QString::number(index ? 2 : 3));
            edits.edits.append(edit);
        }
        QCOMPARE(compat::request(main, [&] { return main.editRecordList("rows", edits); }).status,
                 QString("admitted"));
        for (qsizetype i = 0; i < overlays.size(); ++i)
            QCOMPARE(overlays[i]->placementToken(), previous[i]);
        for (auto *overlay : {overlays[0], overlays[1]})
            QTRY_COMPARE(overlay->value({"volume"}).toInt(), overrides ? 3 : 2);
        edits.generation = main.info({"rows"}).publicationGeneration;
        edits.edits.clear();
        ConfigRecordListEdit move;
        move.op = ConfigRecordListEdit::Op::Move;
        move.index = 0;
        move.to = 1;
        edits.edits.append(move);
        QCOMPARE(compat::request(main, [&] { return main.editRecordList("rows", edits); }).status,
                 QString("admitted"));
        for (qsizetype i = 0; i < overlays.size(); ++i)
            QVERIFY(overlays[i]->placementToken() != previous[i]);
    }
    void draftPreviewInheritsWithoutChangingFrozenFences() {
        QTemporaryDir dir;
        const auto baseFile = dir.filePath("base.json"), mainFile = dir.filePath("main.json");
        compat::put(baseFile, "{\"volume\":7,\"optional\":\"old\"}");
        compat::put(mainFile, "{\"rows\":[{\"id\":\"x\",\"sibling\":false}]}");
        ConfigStore base(baseOptions(baseFile)), main(mainOptions(mainFile));
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *draft = base.draft({{"settings"}});
        QVERIFY(draft->setValue({"settings", "volume"}, 9).accepted);
        auto *scope = draft->previewScope({"settings"});
        QVERIFY(scope && scope->attached());
        QCOMPARE(draft->previewValue({"settings", "volume"}).toInt(), 9);
        QCOMPARE(base.value({"settings", "volume"}).toInt(), 7);
        QVERIFY(!scope->setUser({"volume"}, 99).accepted);
        QCOMPARE(compat::request(main, [&] { return main.openOverlay(selection(main, scope)); })
                     .error.code,
                 QString("overlay-selection"));
        auto *view = open(main, selection(main, scope, ConfigOverlayMode::View));
        auto *live = open(main, selection(main, scope, ConfigOverlayMode::Live));
        QCOMPARE(view->value({"volume"}).toInt(), 9);
        QCOMPARE(live->value({"volume"}).toInt(), 9);
        QVERIFY(draft->setValue({"settings", "volume"}, 10).accepted);
        QTRY_COMPARE(view->value({"volume"}).toInt(), 10);
        QTRY_COMPARE(live->value({"volume"}).toInt(), 10);
        QVERIFY(draft->setValue({"settings", "volume"}, 9).accepted);
        QTRY_COMPARE(view->value({"volume"}).toInt(), 9);
        QTRY_COMPARE(live->value({"volume"}).toInt(), 9);
        QSaveFile foreign(baseFile);
        QVERIFY(foreign.open(QIODevice::WriteOnly));
        QVERIFY(foreign.write("{\"volume\":7,\"optional\":\"foreign\"}") > 0);
        QVERIFY(foreign.commit());
        compat::request(base, [&] { return base.reload(); });
        QCOMPARE(draft->value({"settings", "optional"}).toString(), QString("old"));
        QCOMPARE(draft->previewValue({"settings", "optional"}).toString(), QString("foreign"));
        QCOMPARE(draft->previewValue({"settings", "volume"}).toInt(), 9);
        QTRY_COMPARE(view->value({"optional"}).toString(), QString("foreign"));
        QTRY_COMPARE(live->value({"optional"}).toString(), QString("foreign"));
        QCOMPARE(compat::request(base, [&] { return draft->apply(); }).error.code,
                 QString("draft-conflict"));
        QVERIFY(scope->attached());
        QVERIFY(live->setValue({"volume"}, 11).accepted);
        QCOMPARE(compat::request(main, [&] { return live->save(); }).status, QString("saved"));
        QCOMPARE(base.value({"settings", "volume"}).toInt(), 7);
        QCOMPARE(draft->previewValue({"settings", "volume"}).toInt(), 9);
        const auto persisted = ConfigJsonCodec().decode(compat::bytes(mainFile), "main").raw;
        QCOMPARE(persisted.value("rows")
                     .toList()[0]
                     .toMap()
                     .value("instanceSettings")
                     .toMap()
                     .value("volume")
                     .value<ConfigNumber>()
                     .token(),
                 QString("11"));
        QVERIFY(live->unset({"volume"}));
        compat::request(main, [&] { return live->flush(); });
        QTRY_COMPARE(view->value({"volume"}).toInt(), 9);
        QVERIFY(draft->discard());
        QVERIFY(!scope->attached());
        for (auto *overlay : {view, live}) {
            QTRY_COMPARE(overlay->status(), ConfigOverlayEditor::Status::Error);
            QCOMPARE(overlay->error(), QString("overlay-owner"));
        }
        QVERIFY(draft->setValue({"settings", "volume"}, 9).accepted);
        auto *next = draft->previewScope({"settings"});
        QVERIFY(next && next->attached());
        auto *applied = open(main, selection(main, next, ConfigOverlayMode::View));
        QCOMPARE(compat::request(base, [&] { return draft->apply(); }).status, QString("saved"));
        QCOMPARE(base.value({"settings", "volume"}).toInt(), 9);
        QVERIFY(!next->attached());
        QTRY_COMPARE(applied->error(), QString("overlay-owner"));
        auto *last = draft->previewScope({"settings"}, &main);
        auto *destroyed = open(main, selection(main, last, ConfigOverlayMode::Live));
        delete draft;
        QVERIFY(!last->attached());
        QTRY_COMPARE(destroyed->error(), QString("overlay-owner"));
        ConfigStore restarted(baseOptions(baseFile));
        QTRY_COMPARE(restarted.status(), ConfigStore::Status::Ready);
        QCOMPARE(restarted.value({"settings", "volume"}).toInt(), 9);
    }
    void draftPreviewSelectedAtomicValuesAndNotifications() {
        ConfigStore store(baseOptions());
        QTRY_COMPARE(store.status(), ConfigStore::Status::Ready);
        auto *draft = store.draft({{"settings", "object"}});
        QSignalSpy preview(draft, &ConfigDraft::previewValuesChanged);
        QVERIFY(draft->setValue({"settings", "object"}, QVariantMap{{"a", 9}, {"b", 4}}).accepted);
        QCOMPARE(draft->previewValue({"settings", "object"}).toMap().value("a").toInt(), 9);
        QVERIFY(!draft->previewValue({"settings", "volume"}).isValid());
        QVERIFY(!draft->previewSchema().descriptor({"settings", "volume"}));
        auto *scope = draft->previewScope({"settings"});
        QVERIFY(scope);
        QVERIFY(!scope->info({"volume"}).provenance.declared);
        QVERIFY(!scope->scope({"missing"}));
        QVERIFY(!scope->listModel({"object"}));
        compat::request(store, [&] {
            return store.setUser({"settings", "object"}, QVariantMap{{"a", 1}, {"b", 8}}).requestId;
        });
        QCOMPARE(draft->previewValue({"settings", "object"}).toMap().value("b").toInt(), 4);
        QVERIFY(preview.size() >= 2);
        QVERIFY(draft->conflicted());
    }
    void draftPreviewClosureCancelsEitherLease() {
        for (bool ownerFirst : {false, true})
            for (bool destroy : {false, true}) {
                std::unique_ptr<ConfigStore> main, base;
                if (ownerFirst)
                    main = std::make_unique<ConfigStore>(mainOptions());
                base = std::make_unique<ConfigStore>(baseOptions());
                if (!main)
                    main = std::make_unique<ConfigStore>(mainOptions());
                QTRY_COMPARE(base->status(), ConfigStore::Status::Ready);
                QTRY_COMPARE(main->status(), ConfigStore::Status::Ready);
                auto *draft = base->draft({{"settings"}});
                auto *scope = draft->previewScope({"settings"}, main.get());
                auto &paused = ownerFirst ? *main : *base;
                ConfigStoreTestAccess::run(paused, [](auto &w) { w.holdOverlayLeases(true); });
                QSignalSpy results(main.get(), &ConfigStore::completed);
                main->openOverlay(selection(*main, scope, ConfigOverlayMode::Live));
                QTRY_COMPARE(held(paused), 1);
                if (destroy)
                    delete draft;
                else
                    QVERIFY(draft->discard());
                QTRY_COMPARE(results.size(), 1);
                QCOMPARE(results[0][0].value<ConfigResult>().error.code, QString("overlay-owner"));
                QTRY_COMPARE(held(paused), 0);
                QVERIFY(!scope->attached());
                ConfigStoreTestAccess::run(paused, [](auto &w) { w.holdOverlayLeases(false); });
            }
    }
    void liveOrderedRuntimeWriter() {
        QTemporaryDir dir;
        const auto file = dir.filePath("main.json");
        compat::put(file, "{\"rows\":[{\"id\":\"x\",\"sibling\":false,\"instanceSettings\":{"
                          "\"volume\":2,\"opaque\":{\"keep\":false}}}]}");
        ConfigStore base(baseOptions()), main(mainOptions(file));
        QTRY_VERIFY(base.status() == ConfigStore::Status::Ready &&
                    main.status() == ConfigStore::Status::Ready);
        auto *live = open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
        QSignalSpy completed(live, &ConfigOverlayEditor::completed);
        ConfigStoreTestAccess::run(base, [](auto &w) { w.holdOverlayLeases(true); });
        const auto first = live->setValue({"volume"}, 3);
        QVERIFY(first.accepted);
        QTRY_COMPARE(held(base), 1);
        for (int i = 4; i <= 25; ++i) {
            const auto write = live->setValue({"volume"}, i);
            QVERIFY(write.accepted);
            QVERIFY(write.inputSequence > first.inputSequence);
            QCOMPARE(live->value({"volume"}).toInt(), i);
            QVERIFY(!live->busy());
        }
        // A save submitted before any admission finishes must cover all of them.
        bool stale = false;
        connect(live, &ConfigOverlayEditor::valuesChanged, this,
                [&] { stale |= live->value({"volume"}).toInt() != 25; });
        ConfigStoreTestAccess::run(base, [](auto &w) { w.holdOverlayLeases(false); });
        const auto saved = compat::request(main, [&] { return live->save(); });
        QCOMPARE(saved.status, QString("saved"));
        QVERIFY(!stale);
        QVERIFY(!live->dirty());
        QCOMPARE(saved.publications.size(), 1);
        QVERIFY(saved.publications[0].success);
        QCOMPARE(saved.publications[0].sourceId, QString("main"));
        int accepted = 0;
        for (const auto &args : completed)
            accepted += qvariant_cast<ConfigResult>(args[0]).status == "accepted";
        QCOMPARE(accepted, 23);
        const auto row = ConfigJsonCodec()
                             .decode(compat::bytes(file), "main")
                             .raw.value("rows")
                             .toList()[0]
                             .toMap();
        QCOMPARE(row.value("sibling"), QVariant(false));
        QCOMPARE(row.value("instanceSettings").toMap().value("opaque").toMap().value("keep"),
                 QVariant(false));
        QCOMPARE(
            row.value("instanceSettings").toMap().value("volume").value<ConfigNumber>().token(),
            QString("25"));
        ConfigStore restarted(mainOptions(file));
        QTRY_COMPARE(restarted.status(), ConfigStore::Status::Ready);
        auto *again = open(restarted,
                           selection(restarted, base.scope({"settings"}), ConfigOverlayMode::Live));
        QCOMPARE(again->value({"volume"}).toInt(), 25);
        QCOMPARE(compat::request(main, [&] { return live->flush(); }).status,
                 QString("nothing_to_save"));
    }
    void liveSparseUnsetRefreshAndAdmission() {
        QTemporaryDir dir;
        const auto baseFile = dir.filePath("base.json");
        compat::put(baseFile, "{\"volume\":1}");
        auto options = mainOptions();
        options.admission = [](const ConfigInput &input) {
            return input.path == ConfigPath{"rows"} && input.value.toList()[0]
                                                               .toMap()
                                                               .value("instanceSettings")
                                                               .toMap()
                                                               .value("volume")
                                                               .toInt() == 13
                       ? QString("fixture-admission")
                       : QString();
        };
        ConfigStore base(baseOptions(baseFile)), main(options);
        QTRY_VERIFY(base.status() == ConfigStore::Status::Ready &&
                    main.status() == ConfigStore::Status::Ready);
        auto *scope = base.scope({"settings"});
        auto *live = open(main, selection(main, scope, ConfigOverlayMode::Live));
        QVERIFY(!live->setValue({"volume"}, QString("bad")).accepted);
        QVERIFY(!live->setValue({}, QVariantMap{}).accepted);
        QVERIFY(live->setValue({"volume"}, 1).accepted);
        QCOMPARE(live->value({"volume"}).toInt(), 1);
        QCOMPARE(compat::request(main, [&] { return live->save(); }).status, QString("saved"));
        auto overrides = [&] {
            return main.value({"rows"}).toList()[0].toMap().value("instanceSettings").toMap();
        };
        QVERIFY(!overrides().contains("volume"));
        QVERIFY(overrides().contains("opaque"));
        QSaveFile foreign(baseFile);
        QVERIFY(foreign.open(QIODevice::WriteOnly));
        QVERIFY(foreign.write("{\"volume\":6}") > 0);
        QVERIFY(foreign.commit());
        compat::request(base, [&] { return base.reload(); });
        QTRY_COMPARE(live->value({"volume"}).toInt(), 6);
        QVERIFY(live->setValue({"volume"}, 9).accepted);
        QCOMPARE(compat::request(main, [&] { return live->flush(); }).status, QString("saved"));
        QVERIFY(live->unset({"volume"}));
        QCOMPARE(live->value({"volume"}).toInt(), 6);
        compat::request(main, [&] { return live->flush(); });
        QVERIFY(!overrides().contains("volume"));
        const auto rejected =
            compat::request(main, [&] { return live->setValue({"volume"}, 13).requestId; });
        QCOMPARE(rejected.error.code, QString("fixture-admission"));
        QCOMPARE(live->value({"volume"}).toInt(), 6);
        QVERIFY(live->ready());
        scope->detach();
        QTRY_COMPARE(live->status(), ConfigOverlayEditor::Status::Error);
        QCOMPARE(live->error(), QString("overlay-owner"));
        QVERIFY(!live->setValue({"volume"}, 4).accepted);
        QCOMPARE(compat::request(main, [&] { return live->save(); }).error.code,
                 QString("overlay-owner"));
    }
    void livePlacementLifecycle() {
        for (bool removed : {false, true}) {
            ConfigStore base(baseOptions()), main(mainOptions());
            QTRY_VERIFY(base.status() == ConfigStore::Status::Ready &&
                        main.status() == ConfigStore::Status::Ready);
            auto *live =
                open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
            compat::request(main, [&] {
                return main
                    .setUser({"rows"}, removed ? QVariantList{}
                                               : QVariantList{QVariantMap{{"id", "replacement"}}})
                    .requestId;
            });
            QTRY_COMPARE(live->status(), ConfigOverlayEditor::Status::Error);
            QCOMPARE(live->error(), QString("overlay-identity"));
            QVERIFY(!live->setValue({"volume"}, 4).accepted);
            live->detach();
            QCOMPARE(live->status(), ConfigOverlayEditor::Status::Closed);
        }
    }
    void liveWritesDuringSaveAndMultipleHandles() {
        // Exercise the opposite endpoint acquisition order as well.
        ConfigStore main(mainOptions()), base(baseOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *first =
            open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
        auto *second =
            open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
        QCOMPARE(
            compat::request(main, [&] { return first->setValue({"volume"}, 7).requestId; }).status,
            QString("accepted"));
        ConfigStoreTestAccess::run(
            main, [](auto &w) { w.scheduleBackend({true, ConfigMemoryBackend::Fault::None}); });
        QSignalSpy results(&main, &ConfigStore::completed);
        const auto saveId = first->save();
        QTRY_VERIFY(pendingBackend(main));
        const auto later = first->setValue({"volume"}, 8);
        QVERIFY(later.accepted);
        QVERIFY(second->setValue({"optional"}, QString("second")).accepted);
        const auto latest = first->setValue({"volume"}, 9);
        QVERIFY(latest.accepted);
        QCOMPARE(first->value({"volume"}).toInt(), 9);
        ConfigStoreTestAccess::run(main, [](auto &w) { w.releaseBackend(); });
        QTRY_VERIFY(results.size() >= 4);
        const auto saved = results[0][0].value<ConfigResult>();
        QCOMPARE(saved.requestId, saveId);
        QCOMPARE(saved.status, QString("saved"));
        QVERIFY(saved.inputPrefix < later.inputSequence);
        QCOMPARE(persistedVolume(main), 7);
        QTRY_COMPARE(first->value({"optional"}).toString(), QString("second"));
        QTRY_COMPARE(second->value({"volume"}).toInt(), 9);
        QCOMPARE(first->value({"volume"}).toInt(), 9);
        QCOMPARE(compat::request(main, [&] { return second->flush(); }).status, QString("saved"));
        QCOMPARE(persistedVolume(main), 9);
        QVERIFY(!first->dirty());
        QVERIFY(!second->dirty());
    }
    void liveWritableStrictAndAutoSave() {
        QTemporaryDir evidence;
        ConfigStore base(baseOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        for (bool readOnly : {false, true}) {
            auto options = mainOptions();
            if (readOnly)
                options.layers[0].writable = false;
            else {
                options.layers[0].sources[0].unknownData = ConfigUnknownData::Strict;
                options.evidenceDirectory = evidence.path();
            }
            ConfigStore main(options);
            QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
            const auto result = compat::request(main, [&] {
                return main.openOverlay(
                    selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
            });
            QCOMPARE(result.error.code,
                     readOnly ? QString("overlay-selection") : QString("undeclared-member"));
        }
        auto options = mainOptions();
        auto row = D::leaf(T::Record, QVariantMap{{"id", QString()}});
        row.fields = {{"id", D::leaf(T::String, QString())}};
        row.open = true;
        options.schema = ConfigSchema(D::group({{"rows", D::list(row, {})}}));
        options.layers[0].sources[0].unknownData = ConfigUnknownData::Strict;
        options.evidenceDirectory = evidence.path();
        options.autoSave = true;
        options.autoSaveInterval = 1;
        ConfigStore main(options);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *live = open(main, selection(main, base.scope({"settings"}), ConfigOverlayMode::Live));
        QSignalSpy saved(&main, &ConfigStore::autoSaved);
        QVERIFY(live->setValue({"volume"}, 8).accepted);
        QTRY_VERIFY(!saved.isEmpty());
        QCOMPARE(persistedVolume(main), 8);
        QVERIFY(!live->dirty());
    }
    void requestLookupsAndReservationsPreserveEndpointFences() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        ConfigRetainedGroupOptions group{
            "same", {{"settings", "volume"}}, {{{"settings", "volume"}, true, 2}}, {}};
        const auto capture = compat::request(base, [&] { return base.retainGroup(group); });
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 4).accepted);
        const auto fence = ConfigStoreTestAccess::endpointRevision(base, {"settings", "volume"});
        QCOMPARE(compat::request(base, [&] { return base.retainGroup(group); }).groupToken,
                 capture.groupToken);
        QCOMPARE(ConfigStoreTestAccess::endpointRevision(base, {"settings", "volume"}), fence);
        ConfigRetainedGroupOptions reservation{
            "reservation", {{"settings", "volume"}}, {}, {capture.groupToken}};
        const auto reserved = compat::request(base, [&] { return base.retainGroup(reservation); });
        QCOMPARE(reserved.status, QString("retained"));
        QCOMPARE(ConfigStoreTestAccess::endpointRevision(base, {"settings", "volume"}), fence);
        QCOMPARE(compat::request(base, [&] { return base.retainGroup(reservation); }).groupToken,
                 reserved.groupToken);
        QCOMPARE(ConfigStoreTestAccess::endpointRevision(base, {"settings", "volume"}), fence);
        ConfigStoreTestAccess::run(base, [](auto &w) {
            w.scheduleBackend({false, ConfigMemoryBackend::Fault::BeforeOperation});
        });
        QCOMPARE(compat::request(base, [&] { return base.saveGroup(capture.groupToken); }).status,
                 QString("failed"));
        ConfigStoreTestAccess::run(base, [](auto &w) {
            w.scheduleBackend({false, ConfigMemoryBackend::Fault::BeforeOperation});
        });
        QCOMPARE(compat::request(base, [&] { return base.retryGroup(capture.groupToken); }).status,
                 QString("failed"));
        QCOMPARE(ConfigStoreTestAccess::endpointRevision(base, {"settings", "volume"}), fence);
        QCOMPARE(compat::request(main, [&] { return editor->apply(); }).status, QString("saved"));
        QVERIFY(!editor->conflicted());
        QCOMPARE(persistedVolume(main), 4);
    }
    void openingPendingDiskIntentDoesNotInventForeignGeneration() {
        QTemporaryDir dir;
        const auto file = dir.filePath("main.json");
        const QByteArray bytes("{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":2}}]}");
        compat::put(file, bytes);
        ConfigStore base(baseOptions()), main(mainOptions(file));
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        compat::request(main, [&] {
            return main
                .setUser({"rows"},
                         QVariantList{QVariantMap{
                             {"id", "x"}, {"instanceSettings", QVariantMap{{"volume", 3}}}}})
                .requestId;
        });
        const auto displayed = main.info({"rows"}).publicationGeneration;
        const auto opened = compat::request(
            main, [&] { return main.openOverlay(selection(main, base.scope({"settings"}))); });
        QCOMPARE(opened.status, QString("opened"));
        QCOMPARE(main.info({"rows"}).publicationGeneration, displayed);
        QCOMPARE(compat::bytes(file), bytes);
    }
    void throwingAdmissionSettlesAndReleases() {
        // Isolate the abort if a native exception escapes Qt's dispatcher.
        if (!qEnvironmentVariableIsSet("CONFIGQML_OVERLAY_THROW_CHILD")) {
            QProcess child;
            auto environment = QProcessEnvironment::systemEnvironment();
            environment.insert("CONFIGQML_OVERLAY_THROW_CHILD", "1");
            child.setProcessEnvironment(environment);
            child.start(QCoreApplication::applicationFilePath(),
                        {"throwingAdmissionSettlesAndReleases"});
            QVERIFY(child.waitForFinished(15000));
            QVERIFY2(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0,
                     child.readAllStandardOutput() + child.readAllStandardError());
            return;
        }
        auto options = mainOptions();
        options.admission = [](const ConfigInput &) -> QString {
            throw std::runtime_error("not a public diagnostic");
        };
        ConfigStore base(baseOptions()), main(options);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        const auto receipt = compat::request(main, [&] { return editor->apply(); });
        QCOMPARE(receipt.status, QString("failed"));
        QCOMPARE(receipt.error.code, QString("worker-exception"));
        QCOMPARE(receipt.refreshState, QString("not_refreshed"));
        QVERIFY(editor->dirty());
        QVERIFY(!editor->busy());
        QCOMPARE(editor->value({"volume"}).toInt(), 7);
        QCOMPARE(main.info({"rows"}).latestInput, main.info({"rows"}).workerCovered);
        QCOMPARE(
            compat::request(base, [&] { return base.setUser({"settings", "volume"}, 8).requestId; })
                .status,
            QString("accepted"));
        QCOMPARE(base.snapshot().values.value({"settings", "volume"}).toInt(), 8);
        QCOMPARE(main.value({"rows"})
                     .toList()[0]
                     .toMap()
                     .value("instanceSettings")
                     .toMap()
                     .value("volume")
                     .toInt(),
                 2);
    }
    void scopeClosureReachesLivingView() {
        for (bool destroy : {false, true}) {
            ConfigStore base(baseOptions()), main(mainOptions());
            QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
            QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
            auto *scope = base.scope({"settings"});
            auto *view = open(main, selection(main, scope, ConfigOverlayMode::View));
            if (destroy)
                delete scope;
            else
                scope->detach();
            QTRY_COMPARE(view->status(), ConfigOverlayEditor::Status::Error);
            QCOMPARE(view->error(), QString("overlay-owner"));
            QCOMPARE(compat::request(
                         base, [&] { return base.setUser({"settings", "volume"}, 8).requestId; })
                         .status,
                     QString("accepted"));
            QCOMPARE(view->value({"volume"}).toInt(), 2);
        }
    }
    void sparseDiskRestartOpaque() {
        QTemporaryDir dir;
        const auto mainFile = dir.filePath("main.json"), baseFile = dir.filePath("base.json");
        compat::put(baseFile, "{\"volume\":1}");
        compat::put(mainFile, "{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":2,"
                              "\"opaque\":{\"keep\":false}}}]}");
        const auto baseBytes = compat::bytes(baseFile);
        ConfigStore base(baseOptions(baseFile)), main(mainOptions(mainFile));
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"}, false)));
        QCOMPARE(editor->value({"volume"}).toInt(), 2);
        QVERIFY(!editor->value({"optional"}).isValid());
        QVERIFY(editor->setValue({"volume"}, 1).accepted);
        QVERIFY(editor->setValue({"object"}, QVariantMap{{"a", 7}, {"b", 2}}).accepted);
        QVERIFY(editor->setValue({"list"}, QVariantList{8}).accepted);
        const auto result = compat::request(main, [&] { return editor->apply(); });
        QCOMPARE(result.status, QString("saved"));
        QCOMPARE(result.refreshState, QString("current"));
        QVERIFY(!editor->dirty());
        QVERIFY(!editor->conflicted());
        QCOMPARE(compat::bytes(baseFile), baseBytes);
        ConfigStore restarted(mainOptions(mainFile));
        QTRY_COMPARE(restarted.status(), ConfigStore::Status::Ready);
        const auto overrides =
            restarted.value({"rows"}).toList()[0].toMap().value("instanceSettings").toMap();
        QVERIFY(!overrides.contains("volume"));
        QVERIFY(overrides.contains("opaque"));
        QCOMPARE(overrides.value("object").toMap().size(), 2);
        QVERIFY(editor->setValue({"volume"}, 6).accepted);
        QCOMPARE(compat::request(main, [&] { return editor->resetOverrides(); }).status,
                 QString("saved"));
        QVERIFY(!main.value({"rows"}).toList()[0].toMap().contains("instanceSettings"));
    }
    void cancellationAtEitherOrderedLease() {
        for (bool ownerFirst : {false, true})
            for (int action = 0; action < 6; ++action) {
                std::unique_ptr<ConfigStore> base, main;
                if (ownerFirst) {
                    main = std::make_unique<ConfigStore>(mainOptions());
                    base = std::make_unique<ConfigStore>(baseOptions());
                } else {
                    base = std::make_unique<ConfigStore>(baseOptions());
                    main = std::make_unique<ConfigStore>(mainOptions());
                }
                QTRY_COMPARE(base->status(), ConfigStore::Status::Ready);
                QTRY_COMPARE(main->status(), ConfigStore::Status::Ready);
                auto *scope = base->scope({"settings"});
                auto *editor = open(*main, selection(*main, scope));
                QVERIFY(editor->setValue({"volume"}, 7).accepted);
                auto &heldStore = ownerFirst ? *main : *base;
                ConfigStoreTestAccess::run(heldStore,
                                           [](ConfigWorker &w) { w.holdOverlayLeases(true); });
                QSignalSpy results(main.get(), &ConfigStore::completed);
                bool callback = false;
                const auto id = editor->apply(this, [&](const ConfigResult &) { callback = true; });
                QTRY_COMPARE(held(heldStore), 1);
                if (action == 0)
                    scope->detach();
                else if (action == 1)
                    delete scope;
                else if (action == 2)
                    base->close();
                else if (action == 3)
                    base.reset();
                else if (action == 4)
                    editor->detach();
                else
                    delete editor;
                QTRY_VERIFY(!results.isEmpty());
                QCOMPARE(results[0].first().value<ConfigResult>().requestId, id);
                QCOMPARE(results[0].first().value<ConfigResult>().status, QString("failed"));
                QCOMPARE(results[0].first().value<ConfigResult>().error.code,
                         QString("overlay-owner"));
                QCOMPARE(callback, action < 4);
                if (action < 4) {
                    QVERIFY(editor->dirty());
                    QVERIFY(!editor->busy());
                    QCOMPARE(editor->value({"volume"}).toInt(), 7);
                }
                QCOMPARE(
                    compat::request(*main, [&] { return main->setUser({"other"}, 8).requestId; })
                        .status,
                    QString("accepted"));
                QCOMPARE(main->snapshot().values.value({"other"}).toInt(), 8);
            }
    }
    void openingScopeClosesBeforeItsLeaseTurn() {
        ConfigStore main(mainOptions()), base(baseOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        ConfigStoreTestAccess::run(main, [](ConfigWorker &w) { w.holdOverlayLeases(true); });
        auto *scope = base.scope({"settings"});
        QSignalSpy results(&main, &ConfigStore::completed);
        QSignalSpy opened(&main, &ConfigStore::overlayOpened);
        const auto id = main.openOverlay(selection(main, scope));
        QTRY_COMPARE(held(main), 1);
        scope->detach();
        QTRY_COMPARE(results.size(), 1);
        QCOMPARE(results[0].first().value<ConfigResult>().requestId, id);
        QCOMPARE(results[0].first().value<ConfigResult>().error.code, QString("overlay-owner"));
        QCOMPARE(opened.size(), 0);
        QTRY_COMPARE(held(main), 0);
    }
    void ownerClosesOrFailsDuringHandshake() {
        for (int failure = 0; failure < 3; ++failure) {
            ConfigStore base(baseOptions()), main(mainOptions());
            QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
            QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
            auto *editor = open(main, selection(main, base.scope({"settings"})));
            QVERIFY(editor->setValue({"volume"}, 7).accepted);
            ConfigStoreTestAccess::run(base, [](ConfigWorker &w) { w.holdOverlayLeases(true); });
            QSignalSpy results(&main, &ConfigStore::completed);
            const auto id = editor->apply();
            QTRY_COMPARE(held(base), 1);
            if (failure == 2)
                ConfigStoreTestAccess::run(main, [](ConfigWorker &w) {
                    w.overlayControl([](ConfigWorker &) { throw std::runtime_error("fixture"); });
                });
            else if (failure == 1)
                ConfigStoreTestAccess::run(main, [](ConfigWorker &w) { w.fail("fixture-owner"); });
            else
                main.close();
            QTRY_VERIFY(!results.isEmpty());
            QCOMPARE(results[0].first().value<ConfigResult>().requestId, id);
            QCOMPARE(results[0].first().value<ConfigResult>().status, QString("failed"));
            QVERIFY(!editor->busy());
            QVERIFY(editor->dirty());
            QCOMPARE(editor->value({"volume"}).toInt(), 7);
            QCOMPARE(compat::request(
                         base, [&] { return base.setUser({"settings", "volume"}, 8).requestId; })
                         .status,
                     QString("accepted"));
        }
    }
    void destructionAfterAdmissionKeepsRequestedPersistence() {
        QTemporaryDir dir;
        const auto path = dir.filePath("main.json");
        for (bool destroyOwner : {false, true}) {
            compat::put(path, "{\"rows\":[{\"id\":\"x\"}]}");
            // Delay memory publication of a disjoint route before the JSON
            // owning route. Destroying delivery cannot cancel the admitted save.
            auto options = mainOptions(path);
            // Source prefixes may not overlap in one layer; put the memory
            // disjoint source and JSON route under separate declared groups.
            options.schema = ConfigSchema(
                D::group({{"group", *mainOptions().schema.descriptor({})},
                          {"auxiliary", D::group({{"n", D::leaf(T::SafeInteger, 0)}})}}));
            options.layers[0].sources = {{"a-memory", {"auxiliary"}, {}}, {"main", {"group"}, {}}};
            ConfigStore base(baseOptions());
            auto main = std::make_unique<ConfigStore>(options);
            QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
            QTRY_COMPARE(main->status(), ConfigStore::Status::Ready);
            compat::request(*main, [&] { return main->setUser({"auxiliary", "n"}, 1).requestId; });
            auto selected = selection(*main, base.scope({"settings"}));
            selected.ownerPath = {"group", "rows"};
            selected.ownerGeneration = main->info(selected.ownerPath).publicationGeneration;
            auto *editor = open(*main, selected);
            QVERIFY(editor->setValue({"volume"}, 7).accepted);
            ConfigStoreTestAccess::run(*main, [](ConfigWorker &w) {
                w.scheduleBackend({true, ConfigMemoryBackend::Fault::None});
            });
            bool called = false;
            editor->apply(this, [&](const ConfigResult &) { called = true; });
            QTRY_COMPARE(main->value({"group", "rows"})
                             .toList()[0]
                             .toMap()
                             .value("instanceSettings")
                             .toMap()
                             .value("volume")
                             .toInt(),
                         7);
            // Retain only a test transport to release the held worker after
            // consumer destruction; it owns no QObject or settings graph.
            auto release = ConfigStoreTestAccess::backendRelease(*main);
            if (destroyOwner)
                main.reset();
            else
                delete editor;
            release();
            QTRY_VERIFY(compat::bytes(path).contains("7"));
            QVERIFY(!called);
            ConfigStore restarted(mainOptions(path));
            QTRY_COMPARE(restarted.status(), ConfigStore::Status::Ready);
            auto *reopened = open(restarted, selection(restarted, base.scope({"settings"})));
            QCOMPARE(reopened->value({"volume"}).toInt(), 7);
        }
    }
    void equalIntentConflictAndDiscard() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 9).accepted);
        compat::request(base, [&] { return base.setUser({"settings", "volume"}, 1).requestId; });
        const auto result = compat::request(main, [&] { return editor->apply(); });
        QCOMPARE(result.status, QString("failed"));
        QCOMPARE(result.error.code, QString("overlay-conflict"));
        QVERIFY(editor->dirty());
        QVERIFY(editor->conflicted());
        QCOMPARE(editor->value({"volume"}).toInt(), 9);
        QCOMPARE(main.value({"rows"})
                     .toList()[0]
                     .toMap()
                     .value("instanceSettings")
                     .toMap()
                     .value("volume")
                     .toInt(),
                 2);
        QCOMPARE(compat::request(main, [&] { return editor->discard(); }).status,
                 QString("discarded"));
        QVERIFY(!editor->dirty());
        QVERIFY(!editor->conflicted());
        QCOMPARE(editor->value({"volume"}).toInt(), 2);
    }
    void maskedInvalidAndABAInputsFenceTheBase() {
        for (int action = 0; action < 4; ++action) {
            QTemporaryDir dir;
            const auto file = dir.filePath("base.json");
            compat::put(file, "{\"volume\":1}");
            auto options = baseOptions(file);
            options.layers.append({"environment",
                                   ConfigLayerKind::Environment,
                                   ConfigAdmissionPolicy::FieldFallback,
                                   {{"environment", {"settings"}, {{"volume", 1}}}},
                                   false});
            options.layers.append({"runtime",
                                   ConfigLayerKind::Runtime,
                                   ConfigAdmissionPolicy::FieldFallback,
                                   {{"runtime", {}, {}}},
                                   false});
            ConfigStore base(options), main(mainOptions());
            QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
            QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
            auto *editor = open(main, selection(main, base.scope({"settings"})));
            QVERIFY(editor->setValue({"volume"}, 7).accepted);
            if (action == 0) {
                compat::request(base,
                                [&] { return base.setUser({"settings", "volume"}, 4).requestId; });
                QCOMPARE(base.value({"settings", "volume"}).toInt(), 1);
                QCOMPARE(base.info({"settings", "volume"}).provenance.maskedBy,
                         QString("environment"));
            } else if (action == 1) {
                compat::request(
                    base, [&] { return base.setRuntime({"settings", "volume"}, 1).requestId; });
                QCOMPARE(base.value({"settings", "volume"}).toInt(), 1);
            } else if (action == 2) {
                compat::put(file, "{\"volume\":\"schema-invalid\"}");
            } else {
                compat::request(base,
                                [&] { return base.setUser({"settings", "volume"}, 4).requestId; });
                compat::request(base,
                                [&] { return base.setUser({"settings", "volume"}, 1).requestId; });
            }
            QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                     QString("overlay-conflict"));
            QVERIFY(editor->dirty());
            QVERIFY(editor->conflicted());
            QCOMPARE(editor->value({"volume"}).toInt(), 7);
            QCOMPARE(main.value({"rows"})
                         .toList()[0]
                         .toMap()
                         .value("instanceSettings")
                         .toMap()
                         .value("volume")
                         .toInt(),
                     2);
        }
    }
    void liveAddressFollowsButEditorNeverRetargets() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *scope = base.scope({"settings"});
        auto *view = open(main, selection(main, scope, ConfigOverlayMode::View));
        auto *editor = open(main, selection(main, scope));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        auto row = [](int volume) {
            return QVariantMap{{"id", "x"}, {"instanceSettings", QVariantMap{{"volume", volume}}}};
        };
        for (const auto &rows :
             {QVariantList{row(3), row(2)}, QVariantList{row(4)}, QVariantList{}}) {
            compat::request(main, [&] { return main.setUser({"rows"}, rows).requestId; });
            if (!rows.isEmpty()) {
                QTRY_COMPARE(
                    view->value({"volume"}).toInt(),
                    rows[0].toMap().value("instanceSettings").toMap().value("volume").toInt());
            } else {
                QTRY_COMPARE(view->status(), ConfigOverlayEditor::Status::Error);
                QCOMPARE(view->error(), QString("overlay-identity"));
            }
            QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                     QString("overlay-conflict"));
            QCOMPARE(main.value({"rows"}).toList(), rows);
            QVERIFY(editor->dirty());
            QCOMPARE(editor->value({"volume"}).toInt(), 7);
        }
    }
    void failedResetRetainsExplicitDirtyIntent() {
        QTemporaryDir dir;
        const auto file = dir.filePath("main.json");
        const QByteArray bytes("{\"rows\":[{\"id\":\"x\",\"instanceSettings\":{\"volume\":2}}]}");
        compat::put(file, bytes);
        auto options = mainOptions(file);
        options.fileFault = [](const QString &phase, const QString &) {
            return phase == "write" ? QString("fixture-write") : QString();
        };
        ConfigStore base(baseOptions()), main(options);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(!editor->dirty());
        const auto failed = compat::request(main, [&] { return editor->resetOverrides(); });
        QCOMPARE(failed.status, QString("failed"));
        QCOMPARE(failed.refreshState, QString("not_refreshed"));
        QVERIFY(editor->dirty());
        QVERIFY(!editor->busy());
        QCOMPARE(editor->value({"volume"}).toInt(), 2);
        QCOMPARE(compat::bytes(file), bytes);
    }
    void liveViewFrozenEditorAndReadOnly() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *scope = base.scope({"settings"});
        auto *view = open(main, selection(main, scope, ConfigOverlayMode::View));
        auto *editor = open(main, selection(main, scope));
        QVERIFY(editor->setValue({"volume"}, 9).accepted);
        QVERIFY(!view->setValue({"volume"}, 9).accepted);
        QVERIFY(!view->unset({"volume"}));
        QCOMPARE(compat::request(main, [&] { return view->apply(); }).error.code,
                 QString("overlay-readonly"));
        compat::request(
            base, [&] { return base.setUser({"settings", "optional"}, QString("new")).requestId; });
        QTRY_COMPARE(view->value({"optional"}).toString(), QString("new"));
        QVERIFY(!editor->value({"optional"}).isValid());
        QTRY_VERIFY(editor->conflicted());
        QCOMPARE(editor->value({"volume"}).toInt(), 9);
        scope->detach();
        QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                 QString("overlay-owner"));
        QVERIFY(editor->dirty());
    }
    void placementAndOptions() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto options = selection(main, base.scope({"settings"}));
        options.identityValue = QString("different");
        QCOMPARE(compat::request(main, [&] { return main.openOverlay(options); }).error.code,
                 QString("overlay-identity"));
        options = selection(main, main.scope({}));
        QCOMPARE(compat::request(main, [&] { return main.openOverlay(options); }).error.code,
                 QString("overlay-cycle"));
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        const auto rows = main.value({"rows"});
        compat::request(main, [&] { return main.setUser({"rows"}, rows).requestId; });
        QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                 QString("overlay-conflict"));
        QVERIFY(editor->dirty());
        QVERIFY(!editor->setValue({"volume"}, QString("wrong")).accepted);
        QVERIFY(!editor->setValue({}, QVariantMap{{"volume", 3}}).accepted);
    }
    void postAdmissionChangeKeepsReceiptAndPreview() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        ConfigStoreTestAccess::run(main, [](ConfigWorker &w) {
            w.scheduleBackend({true, ConfigMemoryBackend::Fault::None});
        });
        QSignalSpy results(&main, &ConfigStore::completed);
        const auto id = editor->apply();
        QTRY_COMPARE(main.value({"rows"})
                         .toList()[0]
                         .toMap()
                         .value("instanceSettings")
                         .toMap()
                         .value("volume")
                         .toInt(),
                     7);
        compat::request(base, [&] { return base.setUser({"settings", "volume"}, 4).requestId; });
        ConfigStoreTestAccess::run(main, [](ConfigWorker &w) { w.releaseBackend(); });
        QTRY_VERIFY(!results.isEmpty());
        QCOMPARE(results.last().first().value<ConfigResult>().requestId, id);
        const auto receipt = results.last().first().value<ConfigResult>();
        QCOMPARE(receipt.status, QString("saved"));
        QCOMPARE(receipt.refreshState, QString("stale"));
        QVERIFY(editor->dirty());
        QVERIFY(editor->conflicted());
        QCOMPARE(editor->value({"volume"}).toInt(), 7);
    }
    void admittedSaveNeverCoversOrErasesLaterMainInput() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        ConfigStoreTestAccess::run(main, [](ConfigWorker &w) {
            w.scheduleBackend({true, ConfigMemoryBackend::Fault::None});
        });
        QSignalSpy results(&main, &ConfigStore::completed);
        const auto id = editor->apply();
        QTRY_COMPARE(main.snapshot()
                         .values.value({"rows"})
                         .toList()[0]
                         .toMap()
                         .value("instanceSettings")
                         .toMap()
                         .value("volume")
                         .toInt(),
                     7);
        const auto suffix = main.setUser(
            {"rows"}, QVariantList{QVariantMap{{"id", "x"},
                                               {"instanceSettings", QVariantMap{{"volume", 42}}}}});
        QVERIFY(suffix.accepted);
        ConfigStoreTestAccess::run(main, [](ConfigWorker &w) { w.releaseBackend(); });
        QTRY_VERIFY(results.size() >= 2);
        const auto receipt = results[0].first().value<ConfigResult>();
        QCOMPARE(receipt.requestId, id);
        QCOMPARE(receipt.status, QString("saved"));
        QCOMPARE(receipt.refreshState, QString("stale"));
        QVERIFY(receipt.inputPrefix < suffix.inputSequence);
        for (const auto &coverage : receipt.coverage)
            QVERIFY(coverage.inputThrough < suffix.inputSequence);
        QCOMPARE(persistedVolume(main), 7);
        QTRY_COMPARE(main.snapshot()
                         .values.value({"rows"})
                         .toList()[0]
                         .toMap()
                         .value("instanceSettings")
                         .toMap()
                         .value("volume")
                         .toInt(),
                     42);
        QVERIFY(editor->dirty());
        QVERIFY(editor->conflicted());
        QCOMPARE(editor->value({"volume"}).toInt(), 7);
        QCOMPARE(compat::request(main, [&] { return main.save(); }).status, QString("saved"));
        QCOMPARE(persistedVolume(main), 42);
    }
    void leasesUnrelatedProgressLateMainAndBusy() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        ConfigStoreTestAccess::run(base, [](ConfigWorker &w) { w.holdOverlayLeases(true); });
        QSignalSpy results(&main, &ConfigStore::completed);
        const auto applyId = editor->apply();
        QTRY_COMPARE(held(base), 1);
        QVERIFY(!editor->setValue({"volume"}, 8).accepted);
        QVERIFY(!editor->unset({"volume"}));
        const auto refused = editor->discard();
        const auto unrelated = main.setUser({"other"}, 8);
        QVERIFY(unrelated.accepted);
        QCOMPARE(
            compat::request(base, [&] { return base.setUser({"extra", "n"}, 3).requestId; }).status,
            QString("accepted"));
        QTRY_COMPARE(main.snapshot().values.value({"other"}).toInt(), 8);
        QVERIFY(main.snapshot().inputPrefix < unrelated.inputSequence);
        const auto rows = main.value({"rows"}).toList();
        auto newer = rows;
        auto row = newer[0].toMap();
        row["instanceSettings"] = QVariantMap{{"volume", 42}};
        newer[0] = row;
        QVERIFY(main.setUser({"rows"}, newer).accepted);
        ConfigStoreTestAccess::run(base, [](ConfigWorker &w) { w.holdOverlayLeases(false); });
        QTRY_VERIFY(results.size() >= 4);
        QCOMPARE(results[0].first().value<ConfigResult>().requestId, applyId);
        QCOMPARE(results[0].first().value<ConfigResult>().error.code, QString("overlay-conflict"));
        QCOMPARE(results[1].first().value<ConfigResult>().requestId, refused);
        QCOMPARE(results[1].first().value<ConfigResult>().error.code, QString("overlay-busy"));
        QCOMPARE(main.value({"rows"})
                     .toList()[0]
                     .toMap()
                     .value("instanceSettings")
                     .toMap()
                     .value("volume")
                     .toInt(),
                 42);
        QVERIFY(editor->dirty());
        QCOMPARE(editor->value({"volume"}).toInt(), 7);
        QCOMPARE(compat::request(main, [&] { return main.save(); }).status, QString("saved"));
    }
    void handshakeCancellationAndDeadConsumer() {
        ConfigStore base(baseOptions()), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        ConfigStoreTestAccess::run(base, [](ConfigWorker &w) { w.holdOverlayLeases(true); });
        QSignalSpy results(&main, &ConfigStore::completed);
        const auto id = editor->apply();
        QTRY_COMPARE(held(base), 1);
        ConfigStoreTestAccess::run(base, [](ConfigWorker &w) { w.fail("fixture-owner-failure"); });
        QTRY_VERIFY(!results.isEmpty());
        QCOMPARE(results[0].first().value<ConfigResult>().requestId, id);
        QCOMPARE(results[0].first().value<ConfigResult>().error.code, QString("overlay-owner"));
        QVERIFY(editor->dirty());
        QTRY_COMPARE(held(base), 0);
        QSignalSpy opened(&main, &ConfigStore::overlayOpened);
        auto *context = new QObject;
        bool called = false;
        main.openOverlay(selection(main, base.scope({"settings"})), context,
                         [&](const ConfigResult &) { called = true; });
        delete context;
        compat::request(main, [&] { return main.reload(); });
        QVERIFY(!called);
        QCOMPARE(opened.size(), 0);
    }
    void foreignIdentityMaskedDraftAndProfileFences() {
        QTemporaryDir dir;
        const auto file = dir.filePath("base.json");
        compat::put(file, "{\"volume\":1}");
        ConfigStore base(baseOptions(file)), main(mainOptions());
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *scope = base.scope({"settings"});
        auto *editor = open(main, selection(main, scope));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        QSaveFile replacement(file);
        QVERIFY(replacement.open(QIODevice::WriteOnly));
        QVERIFY(replacement.write("{\"volume\":1}") > 0);
        QVERIFY(replacement.commit());
        QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                 QString("overlay-conflict"));
        QCOMPARE(compat::request(main, [&] { return editor->discard(); }).status,
                 QString("discarded"));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        auto *draft = base.draft({{"settings"}});
        QVERIFY(draft->setValue({"settings", "volume"}, 1).accepted);
        QVERIFY(compat::request(base, [&] { return draft->apply(); }).status != "failed");
        QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                 QString("overlay-conflict"));
        QCOMPARE(compat::request(main, [&] { return editor->discard(); }).status,
                 QString("discarded"));
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        const auto profile = dir.filePath("profile.json");
        compat::put(profile, "{\"format\":1,\"name\":\"same\",\"entries\":[{\"path\":[\"settings\","
                             "\"volume\"],\"present\":true,\"value\":1}]}");
        QVERIFY(compat::request(base, [&] { return base.importProfile(profile); }).status !=
                "failed");
        QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                 QString("overlay-conflict"));
    }
    void normalizedNestedRowsDoNotMaterialize() {
        for (bool screenShape : {false, true}) {
            auto o = mainOptions();
            const auto row = o.schema.descriptor({"rows"})->element.first();
            auto monitor = D::leaf(T::Record, QVariantMap{{"widgets", QVariantList{}}});
            monitor.fields = {{"widgets", D::list(row, {})}};
            if (screenShape) {
                auto widgets = D::leaf(T::Record, QVariantMap{{"left", QVariantList{}}});
                widgets.fields = {{"left", D::list(row, {})}, {"right", D::list(row, {})}};
                widgets.fields["right"].optional = true;
                widgets.fields["right"].defaultValue.reset();
                monitor.fields["widgets"] = widgets;
                monitor.defaultValue =
                    QVariantMap{{"widgets", QVariantMap{{"left", QVariantList{}}}}};
            }
            o.schema = ConfigSchema(D::group({{"rows", D::list(monitor, {})}}));
            const QVariantList widgets{QVariantMap{{"id", "hidden"}},
                                       QVariantMap{{"id", "x"}, {"deprecated", 3}},
                                       QVariantMap{{"id", "x"}, {"deprecated", 4}}};
            o.layers[0].sources[0].raw = {
                {"rows", QVariantList{QVariantMap{
                             {"widgets", screenShape ? QVariant(QVariantMap{{"left", widgets}})
                                                     : QVariant(widgets)}}}}};
            ConfigRecordListPolicySpec policy;
            policy.policyId = "widgets";
            policy.path = {"rows"};
            policy.listPath = {{ConfigValueSelector::Kind::Each},
                               {ConfigValueSelector::Kind::Key, "widgets"}};
            if (screenShape)
                policy.listPath.append({ConfigValueSelector::Kind::Key, "left"});
            policy.keyField = "id";
            policy.preservedFields = {"instanceSettings"};
            policy.pruneUnknown = policy.normalizeFields = true;
            o.recordListPolicies = {policy};
            ConfigStore base(baseOptions()), main(o);
            QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
            QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
            ConfigRecordListMetadata metadata;
            metadata.ready = true;
            metadata.entries = {{"x", true, false, true, {{"injected", false}}}};
            QCOMPARE(compat::request(
                         main, [&] { return main.updateRecordListPolicy("widgets", metadata); })
                         .status,
                     QString("projected"));
            auto selected = selection(main, base.scope({"settings"}));
            selected.entryPath = {{ConfigValueSelector::Kind::Index, {}, 0},
                                  {ConfigValueSelector::Kind::Key, "widgets"}};
            if (screenShape)
                selected.entryPath.append({ConfigValueSelector::Kind::Key, "left"});
            selected.entryPath.append({ConfigValueSelector::Kind::Index, {}, 0});
            auto *editor = open(main, selected);
            QVERIFY(editor->setValue({"volume"}, 7).accepted);
            QCOMPARE(compat::request(main, [&] { return editor->apply(); }).status,
                     QString("saved"));
            auto persisted = std::make_shared<QVariantList>();
            bool inspected = false;
            ConfigStoreTestAccess::run(
                main,
                [persisted, screenShape](ConfigWorker &w) {
                    const auto widgets = w.layers()
                                             ->source("user", "main")
                                             ->raw.value("rows")
                                             .toList()[0]
                                             .toMap()
                                             .value("widgets");
                    *persisted =
                        screenShape ? widgets.toMap().value("left").toList() : widgets.toList();
                    if (screenShape && widgets.toMap().contains("right"))
                        persisted->clear(); // The missing optional list must stay missing.
                },
                this, [&] { inspected = true; });
            QTRY_VERIFY(inspected);
            QCOMPARE(persisted->size(), 3);
            QCOMPARE((*persisted)[0].toMap().value("id").toString(), QString("hidden"));
            QCOMPARE((*persisted)[1].toMap().value("deprecated").toInt(), 3);
            QVERIFY(!(*persisted)[1].toMap().contains("injected"));
            QCOMPARE(
                (*persisted)[1].toMap().value("instanceSettings").toMap().value("volume").toInt(),
                7);
            QVERIFY(!(*persisted)[2].toMap().contains("instanceSettings"));
            QVERIFY(editor->setValue({"volume"}, 8).accepted);
            compat::request(main, [&] { return main.updateRecordListPolicy("widgets", metadata); });
            QCOMPARE(compat::request(main, [&] { return editor->apply(); }).error.code,
                     QString("overlay-conflict"));
        }
    }
    void endpointCyclesAndDetachReleasesDependence() {
        auto common = mainOptions();
        auto root = *common.schema.descriptor({});
        root.fields["settings"] = *baseOptions().schema.descriptor({"settings"});
        common.schema = ConfigSchema(root);
        ConfigStore a(common), b(common);
        QTRY_COMPARE(a.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(b.status(), ConfigStore::Status::Ready);
        auto *editor = open(a, selection(a, b.scope({"settings"})));
        const auto opposite = selection(b, a.scope({"settings"}));
        QCOMPARE(compat::request(b, [&] { return b.openOverlay(opposite); }).error.code,
                 QString("overlay-cycle"));
        editor->detach();
        auto *reverse = open(b, opposite);
        QVERIFY(reverse->ready());
        reverse->detach();
        QCOMPARE(compat::request(a, [&] { return a.save(); }).status, QString("nothing_to_save"));
    }
    void opaquePrototypeAndWideDomains() {
        QTemporaryDir dir;
        auto o = baseOptions();
        auto descriptor = *o.schema.descriptor({});
        descriptor.fields["settings"].fields["wide"] = D::leaf(
            T::UnsignedInteger, QVariant::fromValue(std::numeric_limits<quint64>::max() - 1));
        o.schema = ConfigSchema(descriptor);
        const auto file = dir.filePath("main.json");
        compat::put(file, "{\"outside\":true,\"rows\":[{\"id\":\"x\",\"instanceSettings\":{"
                          "\"wide\":18446744073709551615,\"__proto__\":{\"keep\":false},\"opaque\":"
                          "{\"number\":18446744073709551615}}}]}");
        ConfigStore base(o), main(mainOptions(file));
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        auto *editor = open(main, selection(main, base.scope({"settings"})));
        QCOMPARE(editor->value({"wide"}).toULongLong(), std::numeric_limits<quint64>::max());
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        QCOMPARE(compat::request(main, [&] { return editor->apply(); }).status, QString("saved"));
        QVERIFY(compat::bytes(file).contains("18446744073709551615"));
        ConfigStore restarted(mainOptions(file));
        QTRY_COMPARE(restarted.status(), ConfigStore::Status::Ready);
        const auto saved =
            restarted.value({"rows"}).toList()[0].toMap().value("instanceSettings").toMap();
        QVERIFY(saved.contains("__proto__"));
        QVERIFY(saved.contains("opaque"));
        auto *reopened = open(restarted, selection(restarted, base.scope({"settings"})));
        QCOMPARE(reopened->value({"wide"}).toULongLong(), std::numeric_limits<quint64>::max());
        QVERIFY(!reopened->schema().descriptor({"opaque"}));
    }
    void partialIOKeepsDirtyAndActualRouteFacts() {
        QTemporaryDir dir;
        auto options = mainOptions();
        const auto rows = options.layers[0].sources[0].raw;
        options.schema =
            ConfigSchema(D::group({{"group", *options.schema.descriptor({})},
                                   {"extra", D::group({{"n", D::leaf(T::SafeInteger, 0)}})}}));
        options.layers[0].sources = {{"main", {"group"}, rows}, {"aux", {"extra"}, {}}};
        options.jsonFiles = {{"user", "main", dir.filePath("main.json")},
                             {"user", "aux", dir.filePath("aux.json")}};
        compat::put(dir.filePath("main.json"), "{\"rows\":[{\"id\":\"x\"}]}");
        options.fileFault = [](const QString &phase, const QString &path) {
            return phase == "write" && path.endsWith("aux.json") ? QString("fixture-write")
                                                                 : QString();
        };
        ConfigStore base(baseOptions()), main(options);
        QTRY_COMPARE(base.status(), ConfigStore::Status::Ready);
        QTRY_COMPARE(main.status(), ConfigStore::Status::Ready);
        compat::request(main, [&] { return main.setUser({"extra", "n"}, 8).requestId; });
        auto selected = selection(main, base.scope({"settings"}));
        selected.ownerPath = {"group", "rows"};
        selected.ownerGeneration = main.info(selected.ownerPath).publicationGeneration;
        auto *editor = open(main, selected);
        QVERIFY(editor->setValue({"volume"}, 7).accepted);
        const auto result = compat::request(main, [&] { return editor->apply(); });
        QCOMPARE(result.status, QString("failed"));
        QCOMPARE(result.publicationState, QString("partial"));
        QCOMPARE(result.refreshState, QString("not_refreshed"));
        QVERIFY(result.coveredRevisions.contains("main"));
        QVERIFY(!result.coveredRevisions.contains("aux"));
        QVERIFY(editor->dirty());
        QCOMPARE(editor->value({"volume"}).toInt(), 7);
        const auto raw =
            ConfigJsonCodec{}.decode(compat::bytes(dir.filePath("main.json")), "main").raw;
        QVERIFY(compat::bytes(dir.filePath("main.json")).contains("7"));
        QVERIFY(raw.contains("rows"));
        QVERIFY(!QFileInfo::exists(dir.filePath("aux.json")));
    }
};
QTEST_GUILESS_MAIN(OverlayTest)
#include "test_overlay_editor.moc"
