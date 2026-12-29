#include "caption_evidence.hpp"
#include "window_capture.hpp"
#include "stress_trace.hpp"
#include "desktop.hpp"
#include "video_session.hpp"
#include "window_chrome.hpp"
#include "formaview/telemetry.hpp"
#include "thumbnail.hpp"
#include <QImageReader>
#if defined(FORMAVIEW_MODEL_UI) && defined(FORMAVIEW_TEST_ABC)
#include <Alembic/AbcCoreOgawa/All.h>
#include <Alembic/AbcGeom/All.h>
#endif
#ifdef FORMAVIEW_MODEL_UI
#include "model_session.hpp"
#include "model_view.hpp"
#include "model_document.hpp"
#endif
#ifdef FORMAVIEW_IMAGE_UI
#include "image_jobs.hpp"
#ifdef FORMAVIEW_MODEL_EXPORT
#include "formaview/fbx.hpp"
#endif
#include "image_session.hpp"
#include "image_view.hpp"
#include <cstring>
#endif
#include <QBuffer>
#include <QClipboard>
#include <QDataStream>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLocalSocket>
#include <QMimeData>
#include <QMetaProperty>
#include <QProcess>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlIncubationController>
#include <QLineF>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSaveFile>
#include <QScopeGuard>
#include <QUuid>
#include <QAbstractNativeEventFilter>
#include <QScreen>
#include <QSettings>
#include <QStandardPaths>
#include <QSignalSpy>
#include <QStyleHints>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QWheelEvent>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <thread>
#include <stdexcept>
namespace {
class MissingFixture final : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};
QString requireFixture(const char *variable, bool optional = false) {
  const auto value = QDir::fromNativeSeparators(qEnvironmentVariable(variable));
  if (value.isEmpty() && optional) return {};
  if (value.isEmpty())
    throw MissingFixture(std::string("Missing fixture environment: ") + variable);
  for (const auto &path : value.split(';', Qt::SkipEmptyParts))
    if (!QFileInfo::exists(path))
      throw MissingFixture(std::string(variable) + ": missing fixture " + path.toStdString());
  return value;
}
bool workflowHeadless() {
  return qEnvironmentVariableIsSet("FORMAVIEW_TEST_HEADLESS");
}
#if defined(FORMAVIEW_MODEL_UI) && defined(FORMAVIEW_TEST_ABC)
void writeAbc(const QString &path, int samples, bool varying) {
    namespace A = Alembic::Abc;
    namespace G = Alembic::AbcGeom;
    A::OArchive out(Alembic::AbcCoreOgawa::WriteArchive(), path.toStdString());
    const auto ts = out.addTimeSampling(A::TimeSampling(1.0 / 24, 0));
    G::OXform xform(out.getTop(), "root", ts);
    G::OPolyMesh mesh(xform, varying ? "fluid" : "sheet", ts);
    for (int i = 0; i < samples; ++i) {
      G::XformSample x;
      x.setTranslation(A::V3d(0, .25 * i, 0));
      xform.getSchema().set(x);
      std::vector<A::V3f> p;
      std::vector<std::int32_t> idx, counts;
      std::vector<A::V2f> uv;
      const int strips = varying ? 1 + i : 2;
      for (int k = 0; k <= strips; ++k) {
        p.push_back({static_cast<float>(k), 0, static_cast<float>(i) * .1F});
        p.push_back({static_cast<float>(k), 1, 0});
      }
      for (int k = 0; k < strips; ++k) {
        idx.insert(idx.end(), {2 * k, 2 * k + 1, 2 * k + 3, 2 * k + 2});
        counts.push_back(4);
        for (int c = 0; c < 4; ++c)
          uv.push_back({static_cast<float>(i), static_cast<float>(c) * .25F});
      }
      std::vector<A::N3f> n(idx.size(), {0, 0, 1});
      mesh.getSchema().set(G::OPolyMeshSchema::Sample(
          A::P3fArraySample(p), A::Int32ArraySample(idx), A::Int32ArraySample(counts),
          G::OV2fGeomParam::Sample(A::V2fArraySample(uv), G::kFacevaryingScope),
          G::ON3fGeomParam::Sample(A::N3fArraySample(n), G::kFacevaryingScope)));
    }
  }
#endif
#ifdef FORMAVIEW_IMAGE_UI
// These waits establish correctness states for the same 64 inputs. ASan
// instrumentation is not subject to the Release validation deadlines;
// throughput and latency targets are measured separately.
#if defined(__SANITIZE_ADDRESS__)
constexpr int reviewPreflightWaitMs = 90000;
constexpr int reviewProducerSignalWaitMs = 135000;
#else
constexpr int reviewPreflightWaitMs = 30000;
constexpr int reviewProducerSignalWaitMs = 45000;
#endif
constexpr int reviewProducerPreflightWaitMs = reviewPreflightWaitMs + 5000;
#endif
}
#ifdef Q_OS_WIN
#include <d3d11.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include "monitor_drag.hpp"
#endif

class MeasuredApplication final : public QGuiApplication {
public:
  using QGuiApplication::QGuiApplication;
  bool measure{};
  double maxEventMs{};
  int events{}, over100ms{};
  QJsonArray slowEvents;
  qint64 nativeDownNs{};
  stress_trace::Trace *stressTrace{}; // GUI-only; owned by the active test scope.
  bool notify(QObject *receiver, QEvent *event) override {
    if (QThread::currentThread() != thread() || !measure)
      return QGuiApplication::notify(receiver, event);
    const auto started = std::chrono::steady_clock::now();
    const auto eventType = static_cast<int>(event->type());
    const QPointer<QObject> guardedReceiver(receiver);
    auto *const trace=stressTrace;
    const auto token=trace ? trace->enter(receiver,eventType,started) : stress_trace::Trace::Token{};
    auto unwind=qScopeGuard([&] {
      if(trace) trace->leave(token,std::chrono::steady_clock::now(),true);
    });
    if (!nativeDownNs && event->type()==QEvent::KeyPress &&
        static_cast<QKeyEvent *>(event)->key()==Qt::Key_Down)
      nativeDownNs=std::chrono::duration_cast<std::chrono::nanoseconds>(started.time_since_epoch()).count();
    const auto result = QGuiApplication::notify(receiver, event);
    const auto finished=std::chrono::steady_clock::now();
    if(trace) trace->leave(token,finished);
    unwind.dismiss();
    const auto ms = std::chrono::duration<double, std::milli>(
                        finished - started)
                        .count();
    maxEventMs = std::max(maxEventMs, ms);
    ++events;
    if (ms > 100)
      ++over100ms;
    if (ms > 10) {
      // DeferredDelete and event handlers may destroy their receiver. The
      // diagnostic must not dereference it (or the event) after dispatch.
      const QJsonObject sample{{"ms",ms},{"type",eventType},{"call_id",qint64(token.id)},
        {"receiver",guardedReceiver ? guardedReceiver->metaObject()->className() : "<destroyed>"},
        {"object",guardedReceiver ? guardedReceiver->objectName() : QString{}}};
      if(slowEvents.size()<128) slowEvents.append(sample);
      else {
        int smallest=0;
        for(int i=1;i<slowEvents.size();++i) if(slowEvents[i].toObject().value("ms").toDouble()<slowEvents[smallest].toObject().value("ms").toDouble()) smallest=i;
        if(ms>slowEvents[smallest].toObject().value("ms").toDouble()) slowEvents[smallest]=sample;
      }
    }
    return result;
  }
};
QJsonArray gpuMemory() {
  auto result = QJsonArray{};
#ifdef Q_OS_WIN
  Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    return result;
  auto seen = QSet<QString>{};
  for (UINT i = 0;; ++i) {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
      break;
    if (!adapter)
      break;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> advanced;
    if (FAILED(adapter.As(&advanced)))
      continue;
    DXGI_ADAPTER_DESC1 description{};
    if (FAILED(adapter->GetDesc1(&description)))
      continue;
    const auto luid = QString::number(description.AdapterLuid.HighPart) + ":" +
                      QString::number(description.AdapterLuid.LowPart);
    if (seen.contains(luid))
      continue;
    seen.insert(luid);
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
    if (FAILED(advanced->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)))
      continue;
    if (FAILED(advanced->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared)))
      continue;
    result.append(QJsonObject{
        {"adapter", QString::fromWCharArray(description.Description)},
        {"luid", luid},
        {"process_local_bytes", static_cast<qint64>(local.CurrentUsage)},
        {"process_shared_bytes", static_cast<qint64>(shared.CurrentUsage)}});
  }
#endif
  return result;
}

class DesktopTests final : public QObject {
  Q_OBJECT
  QString root_, fixture_, small_;
  std::unique_ptr<QTemporaryDir> stateDirectory_, fixtureDirectory_;
  std::unique_ptr<Desktop> desktop_;
  std::unique_ptr<QQmlApplicationEngine> engine_;
  QQuickWindow *window_{};
  QJsonObject evidence_;
  QTimer gpuSampler_;
  QString renderLuid_;
  std::atomic<bool> renderDeviceRecorded_{false};
  qint64 peakGpuLocal_{};
#ifdef Q_OS_WIN
  Microsoft::WRL::ComPtr<IDXGIAdapter3> renderAdapter_;
#endif
  void initializeGpuSampler() {
#ifdef Q_OS_WIN
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    QVERIFY(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    for (UINT i = 0;; ++i) {
      Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
      if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
        break;
      if (!adapter)
        break;
      DXGI_ADAPTER_DESC1 desc{};
      if (FAILED(adapter->GetDesc1(&desc)))
        continue;
      const auto luid = QString::number(desc.AdapterLuid.HighPart) + ":" +
                        QString::number(desc.AdapterLuid.LowPart);
      if (luid == renderLuid_) {
        QVERIFY(SUCCEEDED(adapter.As(&renderAdapter_)));
        break;
      }
    }
    QVERIFY(renderAdapter_);
#endif
  }
  void sampleGpu() {
#ifdef Q_OS_WIN
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    if (renderAdapter_ && SUCCEEDED(renderAdapter_->QueryVideoMemoryInfo(
                              0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)))
      peakGpuLocal_ =
          std::max(peakGpuLocal_, static_cast<qint64>(local.CurrentUsage));
#endif
  }
  QList<int> receivedKeys_;
  bool eventFilter(QObject *watched, QEvent *event) override {
    if (event->type() == QEvent::KeyPress)
      receivedKeys_.append(static_cast<QKeyEvent *>(event)->key());
    return QObject::eventFilter(watched, event);
  }
  bool idle() {
    QCoreApplication::processEvents();
    return desktop_->activeTasks() == 0 && !desktop_->busy();
  }
  bool modelPanelsReady() const {
    for(const auto *name:{"modelPaneLoader","modelInspectorLoader"}) {
      const auto *loader=window_->findChild<QObject *>(name);
      if(!loader || loader->property("status").toInt()!=1) return false;
    }
    return true;
  }
  int delegateCount(QQuickItem *item) const {
    auto n = item->objectName() == "fileDelegate" ? 1 : 0;
    for (auto *child : item->childItems())
      n += delegateCount(child);
    return n;
  }
  QQuickItem *item(const char *name) {
    const auto visible = visualItems(window_->contentItem(), QString::fromUtf8(name));
    if (!visible.isEmpty())
      return visible.front();
    for (auto *found : window_->findChildren<QQuickItem *>(name))
      if (found->isVisible() && found->window() == window_)
        return found;
    return nullptr;
  }
  QList<QQuickItem *> visualItems(QQuickItem *root, const QString &name) {
    QList<QQuickItem *> result;
    if (root->objectName() == name && root->isVisible())
      result.append(root);
    for (auto *child : root->childItems())
      result.append(visualItems(child, name));
    return result;
  }
  // Popups can flip or move when their delegates finish the first layout pass.
  void waitForLayoutFrame() {
    QSignalSpy frame(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!frame.isEmpty());
  }
  // Grab the margin of the handle, not the painted centre. A passive indicator
  // or a list delegate overlapping the track must not pass this check.
  void dragVerticalBar(QQuickItem *bar, QQuickItem *view) {
    QVERIFY(bar && view && bar->inherits("QQuickScrollBar"));
    waitForLayoutFrame();
    QVERIFY(bar->property("interactive").toBool());
    QVERIFY(bar->width() >= 16);
    auto *thumb = bar->property("contentItem").value<QQuickItem *>();
    QVERIFY(thumb);
    QTRY_VERIFY(thumb->height() >= 35 && thumb->height() < bar->height());
    const auto before = view->property("contentY").toReal();
    const auto start = thumb->mapToScene({2, thumb->height() * .5}).toPoint();
    const auto end = bar->mapToScene({bar->width() - 2, bar->height() - 1}).toPoint();
    QTest::mouseMove(window_, start);
    QTest::mousePress(window_, Qt::LeftButton, {}, start);
    const bool grabbed = bar->property("pressed").toBool();
    QTest::mouseMove(window_, (start + end) / 2, 20);
    QTest::mouseMove(window_, end, 20);
    QTest::mouseRelease(window_, Qt::LeftButton, {}, end);
    QVERIFY(grabbed);
    QVERIFY(!bar->property("pressed").toBool());
    QTRY_VERIFY(view->property("contentY").toReal() > before + 10);
    QTRY_VERIFY(view->property("atYEnd").toBool());
  }
  QPoint fileTabCenter(QQuickItem *tabs, const QString &path) {
    for (auto *tab : visualItems(tabs, "assetTab"))
      if (tab->property("filePath").toString() == path)
        return tab->mapToScene(tab->boundingRect().center()).toPoint();
    return {-1, -1};
  }
  void clickVisibleMenuItem(const char *name) {
    QTRY_VERIFY(item(name) && item(name)->isEnabled());
    waitForLayoutFrame();
    auto *action = item(name);
    QVERIFY(action);
    QSignalSpy triggered(action, SIGNAL(triggered()));
    const auto center = action->mapToScene(action->boundingRect().center()).toPoint();
    QVERIFY(window_->contentItem()->boundingRect().contains(center));
    QTest::mouseClick(window_, Qt::LeftButton, {}, center);
    QCOMPARE(triggered.count(), 1);
  }
  QImage captureWindow(QQuickWindow *window) {
    const auto image=captureExposedWindow(window);
    if (image.isNull())
      QTest::qFail(qPrintable(QString("Window capture unavailable: window=%1 handle=%2 visible=%3 exposed=%4 visibility=%5 sceneGraph=%6 size=%7x%8")
          .arg(window != nullptr).arg(window && window->handle()).arg(window && window->isVisible())
          .arg(window && window->isExposed()).arg(window ? int(window->visibility()) : -1)
          .arg(window && window->isSceneGraphInitialized()).arg(window ? window->width() : 0)
          .arg(window ? window->height() : 0)), __FILE__, __LINE__);
    return image;
  }
#ifdef FORMAVIEW_IMAGE_UI
  void restorePageReviewUi() {
    auto *workspace = item("workspace");
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    service->setMcpEnabled(false);
    if (auto *settings = window_->findChild<QObject *>("mcpSettingsDialog")) {
      // A hidden dirty draft can make close() open another modal. Reset it
      // through the normal open path and cancel any pending leave callback.
      if (auto *unsaved = window_->findChild<QObject *>("unsavedSettingsDialog"))
        QMetaObject::invokeMethod(unsaved, "close");
      workspace->setProperty("settingsVisible", false);
      QMetaObject::invokeMethod(settings, "open", Q_ARG(QVariant, "general"));
      QMetaObject::invokeMethod(settings, "close");
    }
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("focusMode", false);
    window_->resize(1600, 900);
    desktop_->setLanguage("zh-CN");
  }
#endif
  void save(const QString &name) {
    const auto pixels=captureWindow(window_);
    QVERIFY(pixels.save(root_ + "/" + name + ".png"));
    const auto geometry=window_->geometry();
    QJsonObject capture{{"name",name},{"logical_width",geometry.width()},{"logical_height",geometry.height()},
                        {"physical_png_width",pixels.width()},{"physical_png_height",pixels.height()},
                        {"dpr",window_->devicePixelRatio()},{"x",geometry.x()},{"y",geometry.y()}};
    if(auto *screen=window_->screen()) {
      capture["screen"]=screen->name();
      capture["available_width"]=screen->availableGeometry().width();
      capture["available_height"]=screen->availableGeometry().height();
    }
#ifdef Q_OS_WIN
    RECT client{};
    if(GetClientRect(reinterpret_cast<HWND>(window_->winId()),&client)) {
      capture["native_client_width"]=static_cast<int>(client.right-client.left);
      capture["native_client_height"]=static_cast<int>(client.bottom-client.top);
    }
#endif
    auto captures=evidence_["captures"].toArray(); captures.append(capture); evidence_["captures"]=captures;
    sampleGpu();
  }
#ifdef Q_OS_WIN
  static HWND nativeDialog() {
    HWND result = nullptr;
    EnumWindows([](HWND handle, LPARAM context) -> BOOL {
      DWORD process = 0;
      GetWindowThreadProcessId(handle, &process);
      wchar_t name[32]{};
      if (process == GetCurrentProcessId() && IsWindowVisible(handle) &&
          GetClassNameW(handle, name, 32) && QString::fromWCharArray(name) == "#32770") {
        *reinterpret_cast<HWND *>(context) = handle;
        return FALSE;
      }
      return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
    return result;
  }
#endif
private slots:
  void initTestCase() {
    root_ = QDir::fromNativeSeparators(
        qEnvironmentVariable("FORMAVIEW_UI_TEST_ROOT"));
    QVERIFY(!root_.isEmpty());
    QVERIFY(QDir().mkpath(root_));
    stateDirectory_ = std::make_unique<QTemporaryDir>(root_ + "/state-XXXXXX");
    QVERIFY(stateDirectory_->isValid());
    qputenv("FORMAVIEW_IMAGE_STATE_ROOT", (stateDirectory_->path() + "/image-journal").toUtf8());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                       stateDirectory_->path() + "/settings");
    QVERIFY2(QSettings{}.allKeys().isEmpty(), "GUI run inherited settings from a previous run");
    fixtureDirectory_ = std::make_unique<QTemporaryDir>(root_ + "/fixtures-XXXXXX");
    QVERIFY(fixtureDirectory_->isValid());
    fixture_ = fixtureDirectory_->path() + "/中文目录";
    small_ = fixtureDirectory_->path() + "/其他目录";
    evidence_["state_directory"] = stateDirectory_->path();
    QVERIFY(QDir().mkpath(fixture_));
    QVERIFY(QDir().mkpath(small_));
    for (auto i = 0; i < 10000; ++i) {
      auto file = QFile(fixture_ + QString("/asset%1.obj").arg(i));
      QVERIFY(file.open(QIODevice::WriteOnly));
      QCOMPARE(file.write("# metadata test\n"), 16);
    }
    auto png = QImage(64, 64, QImage::Format_RGBA8888);
    png.fill(Qt::cyan);
    for (auto i = 0; i < 24; ++i)
      QVERIFY(png.save(fixture_ + QString("/图片%1.png").arg(i)));
    QVERIFY(png.save(small_ + "/唯一图片.png"));
    desktop_ = std::make_unique<Desktop>();
    engine_ = std::make_unique<QQmlApplicationEngine>();
    engine_->addImageProvider("thumb",
                              std::make_unique<ThumbnailProvider>().release());
    engine_->setInitialProperties(
        {{"controller", QVariant::fromValue(desktop_.get())}});
    engine_->loadFromModule("FormaView.TestUI", "Main");
    QVERIFY(!engine_->rootObjects().isEmpty());
    window_ = qobject_cast<QQuickWindow *>(engine_->rootObjects().front());
    QVERIFY(window_);
    if (auto *screen = QGuiApplication::primaryScreen()) {
      window_->setScreen(screen);
      window_->setPosition(screen->availableGeometry().topLeft()+QPoint(24,24));
    }
    if (qEnvironmentVariableIsSet("FORMAVIEW_TEST_PASSIVE_WINDOW")) {
      window_->setFlags(window_->flags() | Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput);
      window_->setFlag(Qt::WindowStaysOnTopHint, false);
    }
    if (!workflowHeadless()) installWindowChrome(window_);
#ifdef Q_OS_WIN
    if (!workflowHeadless()) {
    connect(
        window_, &QQuickWindow::beforeRendering, window_,
        [this] {
          if (renderDeviceRecorded_.exchange(true))
            return;
          auto *device = static_cast<ID3D11Device *>(
              window_->rendererInterface()->getResource(
                  window_, QSGRendererInterface::DeviceResource));
          if (!device)
            return;
          Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
          Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
          DXGI_ADAPTER_DESC desc{};
          if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) ||
              FAILED(dxgi->GetAdapter(&adapter)) ||
              FAILED(adapter->GetDesc(&desc)))
            return;
          const auto name = QString::fromWCharArray(desc.Description);
          const auto luid = QString::number(desc.AdapterLuid.HighPart) + ":" +
                            QString::number(desc.AdapterLuid.LowPart);
          QMetaObject::invokeMethod(
              this,
              [this, name, luid] {
                renderLuid_ = luid;
                evidence_["render_adapter"] = QJsonObject{
                    {"name", name}, {"luid", luid}, {"api", "D3D11"}};
              },
              Qt::QueuedConnection);
        },
        Qt::DirectConnection);
    }
#endif
    window_->show();
    QVERIFY(QTest::qWaitForWindowExposed(window_));
    if (!workflowHeadless()) {
      QTRY_VERIFY(!renderLuid_.isEmpty());
      initializeGpuSampler();
      connect(&gpuSampler_, &QTimer::timeout, this, &DesktopTests::sampleGpu);
      gpuSampler_.start(250);
    } else {
      QCOMPARE(QGuiApplication::platformName(), QString("offscreen"));
      QCOMPARE(window_->rendererInterface()->graphicsApi(), QSGRendererInterface::Software);
      evidence_["render_mode"] = "offscreen software; workflow assertions only, no GPU/native-window/visual acceptance";
    }
    evidence_["fixture"] = fixture_;
    evidence_["source"] = "generated directory; 10000 OBJ marker files, 24 "
                          "PNGs; not model compatibility evidence";
  }
  void mixedDpiWorkspaceDrag() {
#ifdef Q_OS_WIN
    if (!qEnvironmentVariableIsSet("FORMAVIEW_TEST_MONITOR_DRAG"))
      QSKIP("Opt-in foreground test requiring two monitors at different native scales");
    const auto screens = QGuiApplication::screens();
    auto *source = window_->screen();
    const auto other = std::find_if(screens.cbegin(), screens.cend(), [source](QScreen *s) {
      return !qFuzzyCompare(s->devicePixelRatio(), source->devicePixelRatio());
    });
    QVERIFY2(other != screens.cend(), "Set different Windows scales before running this test");
    const auto monitorFor = [](QScreen *s) {
      const auto p = s->geometry().topLeft() + QPoint(10, 10);
      return MonitorFromPoint({p.x(), p.y()}, MONITOR_DEFAULTTONULL);
    };
    const auto hwnd = reinterpret_cast<HWND>(window_->winId());
    const auto original = window_->geometry();
    POINT cursor{};
    GetCursorPos(&cursor);
    const auto restore = qScopeGuard([&] {
      desktop_->clearAsset();
      window_->setGeometry(original);
      SetCursorPos(cursor.x, cursor.y);
    });
    window_->resize(1200, 740);
    window_->raise();
    window_->requestActivate();
    QTRY_COMPARE(GetForegroundWindow(), hwnd);
    const auto move = [&](QScreen *dest) {
      QVERIFY(monitor_drag::dragTo(hwnd, monitorFor(dest)));
      QTRY_COMPARE(window_->screen(), dest);
      QTRY_COMPARE(qRound(window_->devicePixelRatio() * 96), int(GetDpiForWindow(hwnd)));
      QCOMPARE(window_->devicePixelRatio(), dest->devicePixelRatio());
      QSignalSpy frames(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!frames.isEmpty());
    };
    const auto clickAt = [&](QQuickItem *control, qreal fraction = .5) {
      if (!control || !control->isVisible() || !control->isEnabled()) return false;
      const auto scene = control->mapToScene({control->width() * fraction, control->height() / 2});
      qInfo() << "native click" << control->objectName() << scene << window_->geometry()
              << GetDpiForWindow(hwnd) << window_->screen()->name();
      return monitor_drag::click(hwnd, monitor_drag::screenPoint(hwnd, scene));
    };
    QTemporaryDir media(root_ + "/displays-XXXXXX");
    QVERIFY(media.isValid());
    for (const auto &name : {"one.png", "two.png", "three.png"})
      QVERIFY(QFile::copy(small_ + "/唯一图片.png", media.filePath(name)));
    desktop_->navigate(media.path());
    QTRY_VERIFY(idle());
    auto *library = item("libraryWorkspace");
    QVERIFY(library);
    library->setProperty("listMode", true);
    const auto card = [&](const QString &name) -> QQuickItem * {
      for (auto *row : visualItems(library, "libraryCard"))
        if (row->property("path").toString() == media.filePath(name)) return row;
      return nullptr;
    };
    QTRY_VERIFY(card("two.png"));
    QSignalSpy libraryFrame(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!libraryFrame.isEmpty());
    save("browse-before-drag");
    QVERIFY(clickAt(card("two.png")));
    QTRY_COMPARE(library->property("selectedPath").toString(), media.filePath("two.png"));
    for (auto *screen : {*other, source}) {
      move(screen);
      if (QTest::currentTestFailed()) return;
      QCOMPARE(library->property("selectedPath").toString(), media.filePath("two.png"));
      QVERIFY(clickAt(card("three.png")));
      QTRY_COMPARE(library->property("selectedPath").toString(), media.filePath("three.png"));
      QVERIFY(clickAt(card("two.png")));
      QTRY_COMPARE(library->property("selectedPath").toString(), media.filePath("two.png"));
      QVERIFY(clickAt(item("workspaceSettings")));
      QTRY_VERIFY(item("closeSettings"));
      auto *popup = window_->findChild<QObject *>("settingsModal");
      QVERIFY(popup);
      auto *panel = popup->property("background").value<QQuickItem *>();
      QVERIFY(panel);
      const auto bounds = panel->mapRectToScene(panel->boundingRect());
      QVERIFY(QLineF(bounds.center(), window_->contentItem()->boundingRect().center()).length() < 3);
      save(QString("settings-%1dpi").arg(GetDpiForWindow(hwnd)));
      QVERIFY(clickAt(item("closeSettings")));
      QTRY_VERIFY(!item("closeSettings"));
      QTest::keyClick(window_, Qt::Key_O, Qt::ControlModifier);
      QTRY_VERIFY_WITH_TIMEOUT(nativeDialog() != nullptr, 10000);
      const auto picker = nativeDialog();
      QVERIFY(picker);
      {
        const auto cancel = qScopeGuard([&] { PostMessageW(picker, WM_COMMAND, IDCANCEL, 0); });
        QCOMPARE(GetAncestor(picker, GA_ROOTOWNER), hwnd);
        QTRY_COMPARE(MonitorFromWindow(picker, MONITOR_DEFAULTTONULL), monitorFor(screen));
        QTRY_COMPARE(GetDpiForWindow(picker), GetDpiForWindow(hwnd));
        RECT rect{};
        QVERIFY(GetWindowRect(picker, &rect));
        qInfo() << "native picker" << GetDpiForWindow(picker) << rect.left << rect.top
                << rect.right << rect.bottom;
      }
      QTRY_VERIFY(!IsWindow(picker));
      QTRY_COMPARE(GetForegroundWindow(), hwnd);
    }
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    desktop_->openPath(clip);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    QTRY_COMPARE_WITH_TIMEOUT(session->status().value("duration").toDouble(), 60., 10000);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    const auto toggleFull = [&](bool enter) {
      QVERIFY(clickAt(item("videoFullscreenButton")));
      QTRY_COMPARE(window_->visibility(), enter ? QWindow::FullScreen : QWindow::Windowed);
      QSignalSpy frames(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!frames.isEmpty());
      QTRY_COMPARE(GetForegroundWindow(), hwnd);
    };
    const auto checkTransport = [&](double target) {
      QVERIFY(clickAt(item("videoPlayToggle")));
      QTRY_VERIFY(!session->status().value("pause").toBool());
      QVERIFY(clickAt(item("videoPlayToggle")));
      QTRY_VERIFY(session->status().value("pause").toBool());
      QVERIFY(clickAt(item("videoSeekTrack"), target / 60.));
      QTRY_COMPARE(session->status().value("time-pos").toDouble(), target);
    };
    for (auto *screen : {*other, source}) {
      move(screen);
      if (QTest::currentTestFailed()) return;
      auto *surface = item("videoViewport");
      QVERIFY(surface);
      const auto pt = monitor_drag::screenPoint(hwnd, surface->mapToScene(surface->boundingRect().center()));
      QVERIFY(SetCursorPos(pt.x, pt.y));
      QTRY_VERIFY(item("videoPlayToggle"));
      QVERIFY(clickAt(item("videoPlayToggle")));
      QTRY_VERIFY(!session->status().value("pause").toBool());
      QVERIFY(clickAt(item("videoPlayToggle")));
      QTRY_VERIFY(session->status().value("pause").toBool());
      const bool outbound = screen == *other;
      auto *slider = item("videoTimeline");
      QVERIFY(slider);
      QSignalSpy seeks(slider->parentItem(), SIGNAL(seekRequested(double)));
      QVERIFY(seeks.isValid());
      QVERIFY(clickAt(item("videoSeekTrack"), outbound ? .25 : .75));
      QTRY_VERIFY(!seeks.isEmpty());
      const double target = outbound ? 15. : 45.;
      QVERIFY(std::abs(seeks.last().first().toDouble() - target) <= .11);
      QTRY_COMPARE(session->status().value("time-pos").toDouble(), target);
      auto *trigger = item("videoRateButton");
      QVERIFY(clickAt(trigger));
      auto *menu = window_->findChild<QObject *>("videoRateMenu");
      QVERIFY(menu);
      QTRY_VERIFY(menu->property("opened").toBool());
      auto *bg = menu->property("background").value<QQuickItem *>();
      QVERIFY(bg);
      const auto bounds = bg->mapRectToScene(bg->boundingRect());
      const auto anchor = trigger->mapRectToScene(trigger->boundingRect());
      QVERIFY(window_->contentItem()->boundingRect().contains(bounds));
      QVERIFY(bounds.bottom() < anchor.top() && std::abs(bounds.right() - anchor.right()) < 2);
      save(QString("video-menu-%1dpi").arg(GetDpiForWindow(hwnd)));
      const auto first = monitor_drag::screenPoint(hwnd, {bounds.center().x(), bounds.top() + 20});
      QVERIFY(monitor_drag::click(hwnd, first));
      QTRY_VERIFY(menu->property("opened").toBool());
      QTest::keyClick(window_, Qt::Key_Escape);
      QTRY_VERIFY(!menu->property("visible").toBool());
      QTRY_VERIFY(std::abs(session->status().value("speed").toDouble() - (outbound ? 1.1 : 1.2)) < .001);
      const auto normal = window_->geometry();
      toggleFull(true);
      if (QTest::currentTestFailed()) return;
      QTRY_COMPARE(window_->geometry(), screen->geometry());
      checkTransport(30.);
      if (QTest::currentTestFailed()) return;
      save(QString("fullscreen-%1dpi").arg(GetDpiForWindow(hwnd)));
      toggleFull(false);
      if (QTest::currentTestFailed()) return;
      QTRY_COMPARE(window_->geometry(), normal);
      checkTransport(15.);
      if (QTest::currentTestFailed()) return;
    }
    // An external operator removes the secondary output only in this opt-in
    // case. The test itself never changes the desktop display configuration.
    if (qEnvironmentVariableIsSet("FORMAVIEW_TEST_REMOVE_SECONDARY")) {
      QCOMPARE(source, QGuiApplication::primaryScreen());
      move(*other);
      if (QTest::currentTestFailed()) return;
      auto *surface = item("videoViewport");
      QVERIFY(surface);
      const auto pt = monitor_drag::screenPoint(hwnd, surface->mapToScene(surface->boundingRect().center()));
      QVERIFY(SetCursorPos(pt.x, pt.y));
      const bool removeInFull = qEnvironmentVariable("FORMAVIEW_TEST_REMOVE_SECONDARY") != "windowed";
      const auto normalSize = window_->size();
      if (removeInFull) {
        QTRY_VERIFY(item("videoFullscreenButton"));
        toggleFull(true);
        if (QTest::currentTestFailed()) return;
      }
      QCOMPARE(window_->screen(), *other);
      QFile ready(root_ + "/ready-to-remove-secondary");
      QVERIFY(ready.open(QIODevice::WriteOnly | QIODevice::Truncate));
      ready.close();
      QTRY_COMPARE_WITH_TIMEOUT(QGuiApplication::screens().size(), 1, 60000);
      QTRY_COMPARE(window_->screen(), source);
      QTRY_COMPARE(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL), monitorFor(source));
      if (removeInFull)
        QTRY_COMPARE(window_->geometry(), source->geometry());
      auto center = monitor_drag::screenPoint(hwnd, surface->mapToScene(surface->boundingRect().center()));
      QVERIFY(SetCursorPos(center.x, center.y));
      if (removeInFull) {
        QTRY_VERIFY(item("videoFullscreenButton"));
        toggleFull(false);
        if (QTest::currentTestFailed()) return;
      }
      QTRY_VERIFY(source->availableGeometry().contains(window_->geometry()));
      QCOMPARE(window_->size(), normalSize);
      checkTransport(30.);
      if (QTest::currentTestFailed()) return;
      save("restored-on-primary");
    }
#else
    QSKIP("Requires a Windows desktop");
#endif
  }
  void inspectFileTabShortcuts() {
    auto *work = item("workspace");
    QVERIFY(work);
    window_->resize(820, 620);
    const auto restore = qScopeGuard([&] { window_->resize(1600, 900); });
    const auto first = fixture_ + "/图片0.png";
    const auto second = small_ + "/唯一图片.png";
    for (const auto &path : {first, second}) {
      desktop_->openPath(path);
      QTRY_COMPARE(work->property("openedPath").toString(), path);
    }
    work->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Tab, Qt::ControlModifier);
    QTRY_COMPARE(work->property("openedPath").toString(), first);
    QTest::keyClick(window_, Qt::Key_Tab, Qt::ShiftModifier | Qt::ControlModifier);
    QTRY_COMPARE(work->property("openedPath").toString(), second);
    QTest::keyClick(window_, Qt::Key_W, Qt::ControlModifier);
    QTRY_COMPARE(work->property("openedPath").toString(), first);
    QTest::keyClick(window_, Qt::Key_W, Qt::ControlModifier);
    QTRY_COMPARE(work->property("currentPage").toString(), QString("browse"));
    QVERIFY(window_->isVisible());
  }
  void fileTabContextMenu() {
    auto *work = item("workspace");
    auto *tabs = item("assetTabs");
    auto *menu = window_->findChild<QObject *>("assetTabMenu");
    QVERIFY(work && tabs && menu);
    const auto current = [&] { return work->property("openedPath").toString(); };
    const auto count = [&] { return tabs->property("count").toInt(); };
    const auto open = [&](const QString &path) {
      desktop_->openPath(path);
      QTRY_COMPARE(current(), path);
    };
    const auto rightClick = [&](const QString &path) {
      QTRY_VERIFY(fileTabCenter(tabs, path).x() >= 0);
      QTest::mouseClick(window_, Qt::RightButton, {}, fileTabCenter(tabs, path));
      QTRY_VERIFY(menu->property("opened").toBool());
      QCOMPARE(menu->property("targetPath").toString(), path);
    };
    const auto a = fixture_ + "/图片0.png", b = fixture_ + "/图片1.png";
    const auto c = fixture_ + "/图片2.png", d = fixture_ + "/图片3.png";
    for (const auto &file : {a, b, c, d}) open(file);
    QTRY_COMPARE(count(), 4);
    const auto revision = desktop_->sessionRevision();
    rightClick(b);
    QCOMPARE(current(), d);
    save("file-tab-context-menu");
    clickVisibleMenuItem("assetTabClose");
    QTRY_COMPARE(count(), 3);
    QCOMPARE(current(), d);
    QCOMPARE(desktop_->sessionRevision(), revision);
    rightClick(c);
    clickVisibleMenuItem("assetTabCloseRight");
    QTRY_COMPARE(count(), 2);
    QTRY_COMPARE(current(), c);
    rightClick(c);
    QVERIFY(item("assetTabCloseRight") && !item("assetTabCloseRight")->isEnabled());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!menu->property("visible").toBool());
    open(d);
    open(a);
    const auto retained = desktop_->sessionRevision();
    rightClick(c);
    clickVisibleMenuItem("assetTabCloseRight");
    QTRY_COMPARE(count(), 2);
    QCOMPARE(current(), a);
    QCOMPARE(desktop_->sessionRevision(), retained);
    open(b);
    rightClick(c);
    clickVisibleMenuItem("assetTabCloseOthers");
    QTRY_COMPARE(count(), 1);
    QTRY_COMPARE(current(), c);
    rightClick(c);
    QVERIFY(item("assetTabCloseOthers") && !item("assetTabCloseOthers")->isEnabled());
    QVERIFY(item("assetTabCloseRight") && !item("assetTabCloseRight")->isEnabled());
    clickVisibleMenuItem("assetTabClose");
    QTRY_COMPARE(count(), 0);
    QTRY_COMPARE(work->property("currentPage").toString(), QString("browse"));
    for (const auto &file : {a, b, c, d}) QVERIFY(QFileInfo::exists(file));
  }
  void fileTabDragReorder() {
    auto *work = item("workspace");
    auto *tabs = item("assetTabs");
    QVERIFY(work && tabs);
    const auto current = [&] { return work->property("openedPath").toString(); };
    const auto point = [&](const QString &path) { return fileTabCenter(tabs, path); };
    const auto a = fixture_ + "/图片0.png", b = fixture_ + "/图片1.png";
    const auto c = fixture_ + "/图片12.png", d = fixture_ + "/图片3.png";
    for (const auto &path : {a, b, c, d}) {
      desktop_->openPath(path);
      QTRY_COMPARE(current(), path);
    }
    QTRY_VERIFY(!desktop_->busy());
    QTRY_VERIFY(point(d).x() > point(c).x() && point(c).x() > point(b).x());
    const auto drag = [&](const QString &from, const QString &to) {
      const auto start = point(from), end = point(to);
      QVERIFY(start.x() >= 0 && end.x() >= 0);
      QTest::mousePress(window_, Qt::LeftButton, {}, start);
      QTest::mouseMove(window_, start + QPoint(start.x() < end.x() ? 20 : -20, 0), 20);
      QTest::mouseMove(window_, end, 20);
      QTest::mouseRelease(window_, Qt::LeftButton, {}, end);
    };
    const auto revision = desktop_->sessionRevision();
    // The adjacent folder button can resize while a different directory loads.
    const auto slotX = [&](const QString &path) { return qRound(tabs->mapFromScene(point(path)).x()); };
    const int firstX = slotX(a), secondX = slotX(b);
    drag(a, d); // B C D A
    QTRY_COMPARE(slotX(b), firstX);
    QVERIFY(slotX(b) < slotX(c) && slotX(c) < slotX(d) && slotX(d) < slotX(a));
    drag(d, b); // D B C A
    QTRY_COMPARE(slotX(d), firstX);
    QTRY_COMPARE(slotX(b), secondX);
    QVERIFY(slotX(b) < slotX(c) && slotX(c) < slotX(a));
    QCOMPARE(tabs->property("count").toInt(), 4);
    QCOMPARE(current(), d);
    QCOMPARE(desktop_->sessionRevision(), revision);
    save("file-tab-reordered");

    work->forceActiveFocus();
    QTRY_VERIFY(work->property("tabShortcutsEnabled").toBool());
    QTest::keyClick(window_, Qt::Key_Tab, Qt::ControlModifier);
    QTRY_COMPARE(current(), b);
    QTest::mouseClick(window_, Qt::RightButton, {}, point(b));
    clickVisibleMenuItem("assetTabCloseRight");
    QTRY_COMPARE(tabs->property("count").toInt(), 2);
    QTRY_VERIFY(point(d).x() >= 0 && point(d).x() < point(b).x());
    QTest::mouseClick(window_, Qt::LeftButton, {}, point(d));
    QTRY_COMPARE(current(), d);
    QTest::keyClick(window_, Qt::Key_W, Qt::ControlModifier);
    QTRY_COMPARE(current(), b);
    QTest::keyClick(window_, Qt::Key_W, Qt::ControlModifier);
    QTRY_COMPARE(tabs->property("count").toInt(), 0);
  }
  void fileTabDragOverflow() {
    auto *work = item("workspace");
    auto *tabs = item("assetTabs");
    QVERIFY(work && tabs);
    const auto size = window_->size();
    const auto restore = qScopeGuard([&] { window_->resize(size); });
    window_->resize(820, 620);
    const auto file = [&](int i) { return fixture_ + QString("/图片%1.png").arg(i); };
    for (int i = 0; i < 12; ++i) {
      desktop_->openPath(file(i));
      QTRY_COMPARE(work->property("openedPath").toString(), file(i));
    }
    QTRY_COMPARE(tabs->property("count").toInt(), 12);
    QTRY_VERIFY(!desktop_->busy());
    // Wait for the deferred positionViewAtIndex and delegate layout before pressing.
    QSignalSpy frame(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!frame.isEmpty());
    const auto point = [&](int i) { return fileTabCenter(tabs, file(i)); };
    QTRY_VERIFY(tabs->property("atXEnd").toBool() && !tabs->property("atXBeginning").toBool());
    const auto revision = desktop_->sessionRevision();
    const auto dragToEdge = [&](bool left) {
      QTRY_VERIFY(tabs->contains(tabs->mapFromScene(point(11))));
      const auto start = point(11);
      const auto edge = tabs->mapToScene({left ? 3. : tabs->width() - 3., tabs->height() / 2}).toPoint();
      QTest::mousePress(window_, Qt::LeftButton, {}, start);
      QTest::mouseMove(window_, start + QPoint(left ? -20 : 20, 0), 20);
      QTest::mouseMove(window_, edge, 20);
      const auto release = qScopeGuard([&] { QTest::mouseRelease(window_, Qt::LeftButton, {}, edge); });
      QTRY_VERIFY(tabs->property("draggedTab").value<QQuickItem *>());
      QTRY_VERIFY_WITH_TIMEOUT(tabs->property(left ? "atXBeginning" : "atXEnd").toBool(), 4000);
    };
    dragToEdge(true);
    if (QTest::currentTestFailed()) return;
    QTRY_VERIFY(point(11).x() >= 0 && point(11).x() < point(0).x());
    dragToEdge(false);
    if (QTest::currentTestFailed()) return;
    QTRY_VERIFY(point(10).x() >= 0 && point(11).x() > point(10).x());
    QCOMPARE(desktop_->sessionRevision(), revision);
    QCOMPARE(tabs->property("count").toInt(), 12);
    QTest::mouseClick(window_, Qt::RightButton, {}, point(11));
    clickVisibleMenuItem("assetTabCloseOthers");
    QTRY_COMPARE(tabs->property("count").toInt(), 1);
    QTest::keyClick(window_, Qt::Key_W, Qt::ControlModifier);
    QTRY_COMPARE(tabs->property("count").toInt(), 0);
  }
  void nativeLibraryNavigation() {
    auto *work = item("workspace");
    QVERIFY(work);
    const auto tab = [&](const QString &key) {
      const auto hits = visualItems(window_->contentItem(), "workspaceTab-" + key);
      QVERIFY(!hits.isEmpty());
      auto *button = hits.front();
#ifdef Q_OS_WIN
      if (!workflowHeadless()) {
        const auto scene = button->mapToScene(button->boundingRect().center());
        POINT p{qRound(scene.x() * window_->devicePixelRatio()), qRound(scene.y() * window_->devicePixelRatio())};
        const auto hwnd = reinterpret_cast<HWND>(window_->winId());
        QVERIFY(ClientToScreen(hwnd, &p));
        QCOMPARE(SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)), LRESULT(HTCLIENT));
      }
#endif
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        button->mapToScene(button->boundingRect().center()).toPoint());
      QTRY_COMPARE(work->property("currentPage").toString(), key);
    };
    tab("browse");
    auto *library = item("libraryWorkspace");
    QVERIFY(library);
    desktop_->navigate(small_);
    QTRY_VERIFY(idle());
    const auto path = small_ + "/唯一图片.png";
    const auto url = QUrl::fromLocalFile(path);
    desktop_->addLibraryFiles({url, url});
    QCOMPARE(desktop_->addedAssets(), QStringList{path});
    desktop_->toggleFavorite(path);
    QCOMPARE(desktop_->favoriteAssets(), QStringList{path});
    QVERIFY(QMetaObject::invokeMethod(library, "choose", Q_ARG(QString, "added")));
    QTRY_VERIFY(!visualItems(library, "libraryCard").isEmpty());
    auto *card = visualItems(library, "libraryCard").front();
    QCOMPARE(card->property("path").toString(), path);
    auto *thumbnail = card->findChild<QQuickItem *>("libraryThumbnail");
    QVERIFY(thumbnail);
    QTRY_COMPARE(thumbnail->property("status").toInt(), 1); // QQuickImage::Ready
    auto *fallback = card->findChild<QQuickItem *>("libraryFallback");
    QVERIFY(fallback);
    QTRY_VERIFY(!fallback->isVisible());
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      card->mapToScene(card->boundingRect().center()).toPoint());
    QTRY_COMPARE(library->property("selectedPath").toString(), path);
    save("native-library");
    QVERIFY(QMetaObject::invokeMethod(library, "openSelection"));
    QTRY_COMPARE(work->property("currentPage").toString(), QString("assets"));
    QTRY_COMPARE(desktop_->asset().value("path").toString(), path);
    const auto revision = desktop_->sessionRevision();
    tab("tasks");
    auto *query = item("taskSearch");
    QVERIFY(query);
    query->setProperty("text", "png");
    tab("conversion");
    tab("browse");
    QVERIFY(QMetaObject::invokeMethod(library, "openSelection"));
    QTRY_COMPARE(work->property("currentPage").toString(), QString("assets"));
    QCOMPARE(desktop_->sessionRevision(), revision);
    tab("tasks");
    QCOMPARE(query->property("text").toString(), QString("png"));
    query->setProperty("text", QString());
    window_->resize(820, 620);
    // Hit-test the tab in the first frame laid out at the new client size.
    QSignalSpy resizedFrame(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!resizedFrame.isEmpty());
    tab("browse");
    QTRY_VERIFY(library->width() <= 820);
    auto *summary = item("librarySelectionSummary");
    QVERIFY(summary);
    QTRY_COMPARE(summary->property("text").toString(), path);
    save("native-library-narrow");
    desktop_->removeLibraryFile(path);
    QVERIFY(desktop_->addedAssets().isEmpty());
    QCOMPARE(desktop_->favoriteAssets(), QStringList{path});
    Desktop reopened;
    QCOMPARE(reopened.favoriteAssets(), QStringList{path});
    desktop_->toggleFavorite(path);
    window_->resize(1600, 900);
    if (const auto examples = qEnvironmentVariable("FORMAVIEW_LIBRARY_EXAMPLES"); !examples.isEmpty()) {
      desktop_->navigate(examples);
      QVERIFY(QMetaObject::invokeMethod(library, "choose", Q_ARG(QString, "directory")));
      QTRY_VERIFY(idle() && desktop_->directory() == examples);
      QTRY_VERIFY(!visualItems(library, "libraryCard").isEmpty());
      QTest::qWait(400);
      save("native-directory");
    }
    tab("assets");
  }
#if defined(FORMAVIEW_IMAGE_UI) && defined(FORMAVIEW_MODEL_UI)
  void nativeInspectorRealSessions() {
    const auto path = [](const char *name) { return qEnvironmentVariable(name); };
    const auto texture = path("FORMAVIEW_REVIEW_TEXTURE");
    const auto gif = path("FORMAVIEW_REVIEW_GIF");
    const auto model = path("FORMAVIEW_REVIEW_MODEL");
    const auto motion = path("FORMAVIEW_REVIEW_MOTION");
    const auto cache = path("FORMAVIEW_REVIEW_CACHE");
    if (texture.isEmpty()) QSKIP("Requires the native inspector review fixture set");
    for (const auto &input : {texture, gif, model, motion, cache}) QVERIFY2(QFileInfo::exists(input), qPrintable(input));
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    const auto switchPage = [&](const QString &key) {
      auto buttons = visualItems(window_->contentItem(), "workspaceTab-" + key);
      QVERIFY(!buttons.isEmpty());
      auto *button = buttons.first();
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        button->mapToScene(button->boundingRect().center()).toPoint());
      QTRY_COMPARE(workspace->property("currentPage").toString(), key);
    };
    QJsonObject reports;
    const auto roundTrip = [&](const QString &name, const QString &source, auto state) {
      const auto revision = desktop_->sessionRevision();
      const auto before = state();
      switchPage("browse");
      switchPage("tasks");
      switchPage("assets");
      QTRY_VERIFY(item("inspectorPane") && item("inspectorPane")->height() > 300);
      QCOMPARE(desktop_->sessionRevision(), revision);
      const auto after = state();
      QCOMPARE(after, before);
      reports[name] = QJsonObject{{"file",source},{"before",QJsonObject::fromVariantMap(before)},
                                  {"after",QJsonObject::fromVariantMap(after)}};
      save(name);
    };
    desktop_->preference("appearance","light");
    desktop_->openPath(texture);
    auto *image = qobject_cast<ImageSession *>(desktop_->image());
    QTRY_VERIFY(image && !image->busy() && item("imageViewport"));
    auto *imageView = qobject_cast<ImageView *>(item("imageViewport"));
    QTRY_VERIFY(imageView && imageView->height() > 240 && imageView->imageRect().width() > 10);
    const auto point = imageView->imageRect().center();
    // Downsampled previews resolve their source pixel on a worker.
    imageView->pinAt(point.x(),point.y());
    QTRY_VERIFY(image->samplePinned() && image->pixel().value("valid").toBool());
    roundTrip("texture",texture,[&]{ auto result = image->pixel(); result["pinned"] = image->samplePinned(); return result; });

    desktop_->openPath(gif);
    QTRY_VERIFY_WITH_TIMEOUT(!image->busy() && image->frameCount() > 3,15000);
    if (image->playing()) image->togglePlay();
    const int index = image->frameCount()/2;
    image->seekFrame(index);
    QTRY_COMPARE(image->frame(),index);
    roundTrip("gif",gif,[&]{ return QVariantMap{{"frame", image->frame()},{"frames",image->frameCount()},
                                                 {"delay_ms",image->frameDelay()},{"playing",image->playing()}}; });

    desktop_->openPath(model);
    auto *scene = qobject_cast<ModelSession *>(desktop_->model());
    QTRY_VERIFY_WITH_TIMEOUT(scene && !scene->busy() && scene->canAttachExternalAnimation(),60000);
    scene->attachExternalAnimation(motion);
    QTRY_VERIFY_WITH_TIMEOUT(!scene->externalBusy() && scene->externalInfo().value("driven").toBool(),60000);
    if (scene->playing()) scene->togglePlay();
    scene->seek(.5);
    auto *view = qobject_cast<ModelView *>(item("modelViewport"));
    QTRY_VERIFY(view && view->height() > 240);
    view->orbit(42,-16);
    view->zoomBy(1.18);
    roundTrip("model-motion",model,[&]{return QVariantMap{{"camera",view->cameraState()},
        {"external",scene->externalInfo()},{"clip",scene->clipIndex()},{"time",scene->time()}};});

    desktop_->openPath(cache);
    QTRY_VERIFY_WITH_TIMEOUT(!scene->busy() && scene->cacheInfo().value("samples").toInt() > 7,60000);
    scene->seekSample(7);
    QTRY_COMPARE_WITH_TIMEOUT(scene->cacheInfo().value("sample").toInt(),7,30000);
    QTRY_VERIFY(item("modelGeometryCacheDetails"));
    roundTrip("alembic",cache,[&]{ const auto info = scene->cacheInfo(); QVariantMap state;
      for (const auto *key : {"sample","samples","time","points","triangles"}) state[key] = info.value(key);
      return state;
    });
    window_->resize(820,620);
    QTRY_VERIFY(workspace->width() < 940);
    QVERIFY(QMetaObject::invokeMethod(workspace,"setFocusMode",Q_ARG(QVariant,true)));
    auto *rail = item("focusInspectorRail");
    QVERIFY(rail);
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      rail->mapToScene(rail->boundingRect().center()).toPoint());
    auto *drawer = window_->findChild<QObject *>("compactInspectorDrawer");
    QVERIFY(drawer);
    QTRY_VERIFY(drawer->property("opened").toBool() && item("modelGeometryCacheDetails"));
    QCOMPARE(scene->cacheInfo().value("sample").toInt(),7);
    save("narrow-cache-inspector");
    QVERIFY(QMetaObject::invokeMethod(drawer,"close"));
    QTRY_VERIFY(!drawer->property("visible").toBool());
    window_->resize(1600,900);
    evidence_["inspector_sessions"] = reports;
    desktop_->preference("appearance","dark");
    QSettings settings;
    settings.sync();
    QVERIFY(QFile::copy(settings.fileName(),root_ + "/dark.ini"));
    desktop_->preference("appearance","light");
    desktop_->clearAsset();
  }
  void nativeWorkspaceRetainsAnimations() {
    const auto examples = qEnvironmentVariable("FORMAVIEW_LIBRARY_EXAMPLES");
    const auto modelPath = qEnvironmentVariable("FORMAVIEW_REVIEW_ANIMATED_FBX");
    if (examples.isEmpty() || modelPath.isEmpty()) QSKIP("Requires GIF and external animation fixtures");
    auto *workspace = item("workspace");
    auto navigate = [&](const QString &page) {
      QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, page)));
      QTRY_COMPARE(workspace->property("currentPage").toString(), page);
    };
    auto *gif = qobject_cast<ImageSession *>(desktop_->image());
    desktop_->openPath(examples + "/GIF_FrameStudy.gif");
    QTRY_VERIFY(gif && gif->frameCount() >= 3 && !gif->busy());
    if (gif->playing()) gif->togglePlay();
    gif->seekFrame(2);
    QTRY_COMPARE(gif->frame(), 2);
    const auto gifRevision = desktop_->sessionRevision();
    navigate("tasks");
    navigate("assets");
    QCOMPARE(gif->frame(), 2);
    QCOMPARE(desktop_->sessionRevision(), gifRevision);

    auto *model = qobject_cast<ModelSession *>(desktop_->model());
    desktop_->openPath(modelPath);
    QTRY_VERIFY_WITH_TIMEOUT(model && !model->busy() && model->canAttachExternalAnimation(), 15000);
    model->attachExternalAnimation(modelPath);
    QTRY_VERIFY_WITH_TIMEOUT(!model->externalBusy() && model->externalInfo().value("driven").toBool(), 15000);
    if (!model->playing()) model->togglePlay();
    QTRY_VERIFY(model->playing());
    navigate("browse");
    QTRY_VERIFY(!model->playing());
    const auto time = model->time();
    const auto clip = model->clipIndex();
    const auto revision = desktop_->sessionRevision();
    navigate("conversion");
    navigate("assets");
    QCOMPARE(desktop_->sessionRevision(), revision);
    QCOMPARE(model->clipIndex(), clip);
    QCOMPARE(model->time(), time);
    QVERIFY(model->externalInfo().value("driven").toBool());
    desktop_->clearAsset();
  }
#endif
  void imageCanvasReadability() {
#ifdef FORMAVIEW_IMAGE_UI
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto primaryPath = dir.filePath("bright.png");
    const auto referencePath = dir.filePath("dark.png");
    QImage fixture(100, 80, QImage::Format_RGB32);
    fixture.fill(Qt::white);
    QVERIFY(fixture.save(primaryPath));
    fixture.fill(Qt::black);
    QVERIFY(fixture.save(referencePath));
    const auto restore = qScopeGuard([&] {
      desktop_->preference("imageCanvasInfo", true);
      desktop_->preference("appearance", "light");
      desktop_->clearAsset();
    });
    window_->resize(1280, 800);
    desktop_->openPath(primaryPath);
    QTRY_VERIFY(item("imagePane") && item("primaryCanvasInfo"));
    auto *pane = item("imagePane");
    pane->setProperty("referencePath", referencePath);
    QTRY_VERIFY(item("comparisonViewport") && item("comparisonCanvasInfo"));
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    auto *reference = qobject_cast<ImageView *>(item("comparisonViewport"));
    QTRY_COMPARE(reference->session()->path(), referencePath);
    auto *session = view->session();
    const auto tiled = session->display().value("tiled");
    const auto restoreTiling = qScopeGuard([&] { session->setting("tiled", tiled); });
    view->session()->setting("tiled", true);
    QTRY_VERIFY(reference->session()->display().value("tiled").toBool());

    // Sample rendered glyphs and their immediate backing, excluding rounded corners.
    const auto readoutContrast = [&](const QImage &frame, QQuickItem *label) {
      const auto rect = label->mapRectToScene(label->boundingRect().adjusted(7, 4, -7, -4));
      const qreal scale = qreal(frame.width()) / window_->width();
      const auto physical = QRectF(rect.topLeft() * scale, rect.size() * scale).toAlignedRect().intersected(frame.rect());
      std::vector<double> light;
      const auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
      for (int y = physical.top(); y <= physical.bottom(); ++y)
        for (int x = physical.left(); x <= physical.right(); ++x) {
          const auto c = frame.pixelColor(x, y);
          light.push_back(.2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF()));
        }
      if (light.empty()) return 0.;
      std::sort(light.begin(), light.end());
      return (light[light.size() * 95 / 100] + .05) / (light[light.size() / 10] + .05);
    };
    for (const auto &theme : {QString("light"), QString("dark")}) {
      desktop_->preference("appearance", theme);
      auto *primaryInfo = item("primaryCanvasInfo");
      auto *referenceInfo = item("comparisonCanvasInfo");
      QVERIFY(primaryInfo && referenceInfo);
      const auto readable = [&] {
        const auto frame = window_->grabWindow();
        return !frame.isNull() && readoutContrast(frame, primaryInfo) >= 4.5 &&
               readoutContrast(frame, referenceInfo) >= 4.5;
      };
      QTRY_VERIFY(readable());
      const auto rendered = window_->grabWindow();
      evidence_["canvas_contrast_" + theme] = QJsonObject{
          {"primary", readoutContrast(rendered, primaryInfo)},
          {"reference", readoutContrast(rendered, referenceInfo)}};
      save("image-canvas-" + theme);
      view->forceActiveFocus();
      QTest::keyClick(window_, Qt::Key_I);
      QTRY_VERIFY(!item("primaryCanvasInfo") && !item("comparisonCanvasInfo"));
      QCOMPARE(QSettings{}.value("preferences").toMap().value("imageCanvasInfo").toBool(), false);
      const auto noOverlay = window_->grabWindow();
      QVERIFY(!noOverlay.isNull());
      for (auto *label : {primaryInfo, referenceInfo}) {
        const auto pt = label->mapToScene(label->boundingRect().center()) * (qreal(noOverlay.width()) / window_->width());
        const auto c = noOverlay.pixelColor(pt.toPoint());
        QVERIFY(label == primaryInfo ? c.red() > 240 : c.red() < 15);
      }
      auto *more = item("imageMoreButton");
      QVERIFY(more);
      QTest::mouseClick(window_, Qt::LeftButton, {}, more->mapToScene(more->boundingRect().center()).toPoint());
      QTRY_VERIFY(item("toggleImageCanvasInfo"));
      // The Menu's ListView lays out its delegates on the next rendered frame.
      QSignalSpy menuFrame(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!menuFrame.isEmpty());
      auto *toggle = item("toggleImageCanvasInfo");
      QVERIFY(toggle);
      QVERIFY(!toggle->property("checked").toBool());
      const auto target = toggle->mapToScene(toggle->boundingRect().center()).toPoint();
      QVERIFY(window_->contentItem()->boundingRect().contains(target));
      QSignalSpy triggered(toggle, SIGNAL(triggered()));
      QTest::mouseClick(window_, Qt::LeftButton, {}, target);
      QCOMPARE(triggered.size(), 1);
      QTRY_VERIFY(item("primaryCanvasInfo") && item("comparisonCanvasInfo"));
    }
    view->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_I);
    QTRY_VERIFY(!item("primaryCanvasInfo"));
    pane->setProperty("referencePath", "");
    QTRY_VERIFY(!item("comparisonViewport"));
    pane->setProperty("referencePath", dir.filePath("missing.png"));
    QTRY_VERIFY(item("comparisonCanvasNotice"));
    QTRY_VERIFY(item("comparisonCanvasNotice") && item("comparisonCanvasNotice")->property("warning").toBool());
    QVERIFY(!item("comparisonCanvasInfo"));
#else
    QSKIP("Requires image preview");
#endif
  }
  void previewCropExport() {
#ifdef FORMAVIEW_IMAGE_UI
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto original = dir.filePath("贴图.png");
    const auto destination = dir.filePath("裁剪.png");
    QImage source(96, 64, QImage::Format_RGBA64);
    for (int y = 0; y < source.height(); ++y) {
      auto *row = reinterpret_cast<QRgba64 *>(source.scanLine(y));
      for (int x = 0; x < source.width(); ++x)
        row[x] = QRgba64::fromRgba64(x * 607, y * 977, x * 37 + y, 32767);
    }
    QVERIFY(source.save(original));
    desktop_->openPath(original);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QTRY_COMPARE(session->path(), original);
    QTRY_VERIFY(item("imageCropButton") && item("imageCropButton")->isEnabled());
    session->setting("channel", 0);
    QVERIFY(QMetaObject::invokeMethod(item("imageCropButton"), "clicked"));
    QTRY_VERIFY(item("imageCropLayer") && item("cropField0"));
    QTest::qWait(80);
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view && view->zoom() > 1);
    const auto at = [view](int x, int y) {
      return view->mapToScene(view->imageRect().topLeft() +
          QPointF(x + .5, y + .5) * view->zoom()).toPoint();
    };
    QTest::mousePress(window_, Qt::LeftButton, {}, at(35, 28));
    QTest::mouseMove(window_, at(7, 9), 25);
    QTest::mouseRelease(window_, Qt::LeftButton, {}, at(7, 9));
    QRect expected(7, 9, 29, 20);
    auto *pane = item("imagePane");
    QVERIFY(pane);
    QTRY_COMPARE(pane->property("crop").toRect(), expected);
    const auto dragPixels = [&](QPointF from, QPointF to) {
      const auto screen = [view](QPointF p) {
        return view->mapToScene(view->imageRect().topLeft() + p * view->zoom()).toPoint();
      };
      QTest::mousePress(window_, Qt::LeftButton, {}, screen(from));
      QTest::mouseMove(window_, screen(to), 12);
      QTest::mouseRelease(window_, Qt::LeftButton, {}, screen(to));
    };
    // The drag starts in source coordinates; the opposite edge stays fixed.
    for (int y = -1; y <= 1; ++y) {
      for (int x = -1; x <= 1; ++x) {
        if (!x && !y) continue;
        const QPointF handle(expected.x() + expected.width() * (x + 1) / 2.,
                             expected.y() + expected.height() * (y + 1) / 2.);
        const QPointF delta(x * 3, y * 2);
        dragPixels(handle, handle + delta);
        QTRY_COMPARE(pane->property("crop").toRect(),
                     expected.adjusted(x < 0 ? -3 : 0, y < 0 ? -2 : 0, x > 0 ? 3 : 0, y > 0 ? 2 : 0));
        dragPixels(handle + delta, handle);
        QTRY_COMPARE(pane->property("crop").toRect(), expected);
      }
    }
    dragPixels({18, 17}, {23, 20});
    expected.translate(5, 3);
    QTRY_COMPARE(pane->property("crop").toRect(), expected);
    dragPixels({24, 21}, {0, 0});
    expected.moveTopLeft({0, 0});
    QTRY_COMPARE(pane->property("crop").toRect(), expected);
    dragPixels({0, 0}, {47, 44});
    QTRY_COMPARE(pane->property("crop").toRect(), QRect(28, 19, 1, 1));
    dragPixels({40.5, 28.5}, {50.5, 40.5});
    expected = QRect(40, 28, 11, 13);
    QTRY_COMPARE(pane->property("crop").toRect(), expected);
    dragPixels({51, 41}, {54, 43});
    expected.setSize({14, 15});
    QTRY_COMPARE(pane->property("crop").toRect(), expected);
    QCOMPARE(item("cropField2")->property("value").toInt(), expected.width());
    auto *picker = window_->findChild<QObject *>("imageCropPicker");
    QVERIFY(picker);
    QVERIFY(picker->setProperty("selectedFile", QUrl::fromLocalFile(destination)));
    QVERIFY(QMetaObject::invokeMethod(picker, "accepted"));
    QTRY_VERIFY_WITH_TIMEOUT(!session->exporting(), 10000);
    QVERIFY2(session->exportError().isEmpty(), qPrintable(session->exportError()));
    QCOMPARE(QImage(destination).convertToFormat(source.format()), source.copy(expected));
    using formaview::imaging::ImageDocument;
    const auto png = ImageDocument::open(destination.toStdWString()).decode(0);
    for (const auto ext : {"dds", "tiff"}) {
      const auto other = dir.filePath(QString("crop.") + ext);
      session->exportCrop(other, expected);
      QTRY_VERIFY_WITH_TIMEOUT(!session->exporting(), 10000);
      QVERIFY2(session->exportError().isEmpty(), qPrintable(session->exportError()));
      const auto crop = ImageDocument::open(other.toStdWString()).decode(0);
      QCOMPARE(crop.data_window.width, png.data_window.width);
      QCOMPARE(crop.data_window.height, png.data_window.height);
      QCOMPARE(crop.channels.size(), png.channels.size());
      for (size_t c = 0; c < png.channels.size(); ++c) {
        QCOMPARE(crop.channels[c].name, png.channels[c].name);
        QVERIFY(crop.channels[c].samples.bytes == png.channels[c].samples.bytes);
      }
    }
    session->exportCrop(original, expected);
    QTRY_VERIFY_WITH_TIMEOUT(!session->exporting(), 10000);
    QVERIFY(!session->exportError().isEmpty());
    QCOMPARE(QImage(original).convertToFormat(source.format()), source);
    session->exportCrop(dir.filePath("outside.png"), QRect(-1, 3, 2, 2));
    QVERIFY(!session->exportError().isEmpty());
    QVERIFY(!QFileInfo::exists(dir.filePath("outside.png")));
    // EXR coordinates in the crop UI start at the data window's top left.
    formaview::ImageSubresource hdr;
    hdr.data_window = hdr.display_window = {-8, 11, 3, 2};
    formaview::Buffer samples;
    const std::array<float, 6> values{-4.f, 0.f, 1.f, -2.f, 3.25f, 80.f};
    samples.scalar = formaview::ScalarType::Float32;
    samples.element_count = values.size();
    samples.bytes.resize(sizeof(values));
    std::memcpy(samples.bytes.data(), values.data(), sizeof(values));
    hdr.channels.push_back({"depth.Z", std::move(samples), formaview::SampleEncoding::Numeric});
    const auto exr = formaview::imaging::encode_professional(hdr, {});
    QFile inputExr(dir.filePath("depth.exr"));
    QVERIFY(inputExr.open(QIODevice::WriteOnly));
    QCOMPARE(inputExr.write(reinterpret_cast<const char *>(exr.data()), exr.size()), qint64(exr.size()));
    inputExr.close();
    session->open(inputExr.fileName());
    QTRY_COMPARE(session->path(), inputExr.fileName());
    const auto outExr = dir.filePath("detail.exr");
    session->exportCrop(outExr, QRect(1, 1, 2, 1));
    QTRY_VERIFY_WITH_TIMEOUT(!session->exporting(), 10000);
    QVERIFY2(session->exportError().isEmpty(), qPrintable(session->exportError()));
    const auto detail = ImageDocument::open(outExr.toStdWString()).decode(0);
    QCOMPARE(detail.data_window.x, 0);
    QCOMPARE(detail.channels.at(0).name, std::string("depth.Z"));
    QCOMPARE(formaview::imaging::value(detail.channels.at(0), 0), 3.25);
    QCOMPARE(formaview::imaging::value(detail.channels.at(0), 1), 80.);
    // Two composited GIF frames, first red and second blue.
    QFile gif(dir.filePath("frames.gif"));
    QVERIFY(gif.open(QIODevice::WriteOnly));
    gif.write(QByteArray::fromBase64("R0lGODlhBAADAIEAAP8AAAAAAAAAAAAAACH5BAAIAAAALAAAAAAEAAMAAAgIAAEIHEhQYEAAIfkEAQgAAQAsAAAAAAQAAwCBAAD/AAAAAAAAAAAACAgAAQgcSFBgQAA7"));
    gif.close();
    session->open(gif.fileName());
    QTRY_COMPARE(session->path(), gif.fileName());
    if (session->playing()) session->togglePlay();
    session->seekFrame(1);
    QTRY_COMPARE(session->frame(), 1);
    const auto outGif = dir.filePath("frame.png");
    session->exportCrop(outGif, QRect(2, 1, 2, 2));
    QTRY_VERIFY_WITH_TIMEOUT(!session->exporting(), 10000);
    QVERIFY2(session->exportError().isEmpty(), qPrintable(session->exportError()));
    const QImage gifCrop(outGif);
    QCOMPARE(gifCrop.size(), QSize(2, 2));
    QCOMPARE(gifCrop.pixelColor(1, 1), QColor(Qt::blue));
#else
    QSKIP("Requires image preview");
#endif
  }
  void compareFolderImages() {
#ifdef FORMAVIEW_IMAGE_UI
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto original = dir.filePath("原图.png");
    const auto revised = dir.filePath("导出.png");
    QImage source(160, 80, QImage::Format_RGB32), converted(80, 120, QImage::Format_RGB32);
    source.fill(Qt::red);
    converted.fill(Qt::green);
    QVERIFY(source.save(original) && converted.save(revised));
    desktop_->openPath(original);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    QTRY_COMPARE(desktop_->count(), 2);
    auto *files = static_cast<FileList *>(desktop_->files());
    QTRY_VERIFY(files->indexOf(revised) >= 0);
    desktop_->select(files->indexOf(revised), Qt::ControlModifier);
    QTRY_COMPARE(desktop_->selectedImages().size(), 2);
    QTRY_VERIFY(item("imageCompareToggle") && item("imageCompareToggle")->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(item("imageCompareToggle"), "clicked"));
    auto *primary = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(primary);
    QTRY_VERIFY(item("comparisonViewport"));
    auto *reference = qobject_cast<ImageView *>(item("comparisonViewport"));
    QVERIFY(reference && reference->session());
    QTRY_COMPARE(reference->session()->path(), revised);
    QTRY_VERIFY_WITH_TIMEOUT(reference->width() > 20 && !reference->imageRect().isEmpty(), 3000);
    QVERIFY(primary->fitMode() && reference->fitMode());
    primary->session()->setting("channel", 1);
    QTRY_COMPARE(reference->session()->display()["channel"].toInt(), 1);
    primary->session()->setting("channel", -1);
    QTRY_COMPARE(reference->session()->display()["channel"].toInt(), -1);
    const auto centre = [](ImageView *v) {
      const auto rect = v->imageRect();
      const auto relative = v->boundingRect().center() - rect.topLeft();
      return QPointF(relative.x() / rect.width(), relative.y() / rect.height());
    };
    const auto aligned = [&] {
      return std::abs(reference->pixelScale() - primary->pixelScale()) < 1e-6 &&
             QLineF(centre(reference), centre(primary)).length() < 1e-6;
    };
    primary->actual();
    primary->setPan(QPointF(8, -12));
    QTRY_VERIFY(aligned());
    QVERIFY(primary->pixelScale() > .999 && primary->pixelScale() < 1.001);
    const QPointF cursor = reference->mapToScene(reference->boundingRect().center() + QPointF(10, 4));
    QWheelEvent wheel(cursor, window_->mapToGlobal(cursor.toPoint()), {}, QPoint(0, 120),
                      Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(window_, &wheel);
    QTRY_VERIFY(primary->pixelScale() > 1.1 && aligned());
    const auto before = centre(primary);
    QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, cursor.toPoint());
    QTest::mouseMove(window_, cursor.toPoint() + QPoint(12, 8));
    QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, cursor.toPoint() + QPoint(12, 8));
    QTRY_VERIFY(aligned() && QLineF(before, centre(primary)).length() > .01);
    primary->fit();
    QTRY_VERIFY(reference->fitMode());
    const auto frame = window_->grabWindow();
    QVERIFY(!frame.isNull());
    const auto colorAt = [&](ImageView *v) {
      const auto pt = v->mapToScene(v->boundingRect().center());
      return frame.pixelColor(qRound(pt.x() * frame.width() / window_->width()),
                              qRound(pt.y() * frame.height() / window_->height()));
    };
    const auto left = colorAt(primary), right = colorAt(reference);
    QVERIFY(left.red() > 200 && left.green() < 35 && left.blue() < 35);
    QVERIFY(right.green() > 200 && right.red() < 35 && right.blue() < 35);
    QVERIFY(QMetaObject::invokeMethod(item("imageCompareToggle"), "clicked"));
    QTRY_VERIFY(!item("comparisonViewport"));
    QCOMPARE(desktop_->asset().value("path").toString(), original);
    QCOMPARE(primary->session()->path(), original);
    // Exercise the file picker's result path separately from the two-row selection.
    auto *picker = window_->findChild<QObject *>("imageComparisonPicker");
    QVERIFY(picker);
    const auto damaged = dir.filePath("损坏.png");
    QFile file(damaged);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write("invalid"), 7);
    file.close();
    QVERIFY(picker->setProperty("selectedFile", QUrl::fromLocalFile(damaged)));
    QVERIFY(QMetaObject::invokeMethod(picker, "accepted"));
    QTRY_VERIFY(item("comparisonViewport"));
    auto *failed = qobject_cast<ImageView *>(item("comparisonViewport"));
    QVERIFY(failed && failed->session());
    QTRY_VERIFY(!failed->session()->error().isEmpty());
    QCOMPARE(primary->session()->path(), original);
    desktop_->openPath(revised);
    QTRY_COMPARE(primary->session()->path(), revised);
    QTRY_VERIFY(!item("comparisonViewport"));
#else
    QSKIP("Requires image preview");
#endif
  }
  void folderImageNavigation() {
#ifdef FORMAVIEW_IMAGE_UI
    QTemporaryDir folder;
    QVERIFY(folder.isValid());
    const auto first = folder.filePath("item2.png");
    const auto last = folder.filePath("item10.png");
    QImage pixel(8, 8, QImage::Format_RGB32);
    pixel.fill(Qt::red);
    QVERIFY(pixel.save(first));
    QVERIFY(pixel.save(last));
    QVERIFY(QFile::copy(QFINDTESTDATA("fixtures/seek-clock.mp4"), folder.filePath("item3.mp4")));
    QVERIFY(QDir().mkpath(folder.filePath("item5.png")));
    desktop_->openPath(first);
    QTRY_COMPARE(desktop_->nextImage(), last);
    QTRY_VERIFY(item("nextFolderImage") && item("nextFolderImage")->isEnabled());
    QVERIFY(!item("previousFolderImage")->isEnabled());
    auto *next = item("nextFolderImage");
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      next->mapToScene(next->boundingRect().center()).toPoint());
    QTRY_COMPARE(desktop_->asset().value("path").toString(), last);
    QVERIFY(!item("nextFolderImage")->isEnabled());
    auto *view = item("imageViewport");
    QVERIFY(view);
    view->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_PageUp);
    QTRY_COMPARE(desktop_->asset().value("path").toString(), first);
    desktop_->filter("", 0, 1);
    QTRY_COMPARE(desktop_->previousImage(), last);
    QVERIFY(desktop_->nextImage().isEmpty());
    desktop_->filter("item2", 0, 0);
    QTRY_VERIFY(!desktop_->busy());
    QVERIFY(desktop_->previousImage().isEmpty() && desktop_->nextImage().isEmpty());
    desktop_->clearAsset();
#else
    QSKIP("Requires image preview");
#endif
  }
  void sourceFileActionsOnOpenAlembic() {
#if defined(FORMAVIEW_MODEL_UI) && defined(FORMAVIEW_TEST_ABC)
    QTemporaryDir media;
    QVERIFY(media.isValid());
    const auto original = media.filePath("original.abc");
    const auto occupied = media.filePath("occupied.abc");
    const auto renamed = media.filePath("renamed.abc");
    writeAbc(original, 1, false);
    writeAbc(occupied, 2, true);
    const auto contents = [](const QString &path) {
      QFile file(path);
      return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    const auto before = contents(original);
    const auto neighbor = contents(occupied);
    QVERIFY(!before.isEmpty() && !neighbor.isEmpty() && before != neighbor);

    Desktop browser;
    auto *model = qobject_cast<ModelSession *>(browser.model());
    QVERIFY(model);
    browser.openPath(original);
    QTRY_VERIFY_WITH_TIMEOUT(model->geometryCache() && !model->busy(), 15000);
    QSignalSpy changes(&browser, &Desktop::sourceFileChanged);
    QVERIFY(!browser.renameSourceFile(original, "occupied.abc").isEmpty());
    QCOMPARE(contents(original), before);
    QCOMPARE(contents(occupied), neighbor);
    QCOMPARE(changes.size(), 0);
    QVERIFY(model->geometryCache());

    const auto renameError = browser.renameSourceFile(original, "renamed.abc");
    QVERIFY2(renameError.isEmpty(), qPrintable(renameError));
    QVERIFY(!QFileInfo::exists(original));
    QCOMPARE(contents(renamed), before);
    QTRY_VERIFY_WITH_TIMEOUT(browser.asset().value("path").toString() == renamed &&
                             model->geometryCache() && !model->busy(), 15000);
    const auto trashError = browser.trashSourceFile(renamed);
    QVERIFY2(trashError.isEmpty(), qPrintable(trashError));
    QVERIFY(!QFileInfo::exists(renamed));
    QCOMPARE(contents(occupied), neighbor);
    QVERIFY(browser.asset().isEmpty());
    QCOMPARE(changes.size(), 2);
#else
    QSKIP("Alembic preview is unavailable in this build");
#endif
  }

  void libraryMultiSelectAndTrash_data() {
    QTest::addColumn<bool>("list");
    QTest::addColumn<QString>("collection");
    QTest::newRow("directory-grid") << false << QString("directory");
    QTest::newRow("directory-list") << true << QString("directory");
    QTest::newRow("added-list") << true << QString("added");
    QTest::newRow("favorites-grid") << false << QString("favorites");
  }
  void libraryMultiSelectAndTrash() {
    QFETCH(bool, list);
    QFETCH(QString, collection);
    QTemporaryDir media(root_ + "/multi-trash-XXXXXX");
    QVERIFY(media.isValid());
    QStringList paths;
    QList<QUrl> urls;
    for (auto name : {"alpha.png", "bravo.png", "charlie.png", "delta.png"}) {
      const auto path = media.filePath(name);
      QVERIFY(QFile::copy(small_ + "/唯一图片.png", path));
      paths.append(path);
      urls.append(QUrl::fromLocalFile(path));
      if (collection == "favorites") desktop_->toggleFavorite(path);
    }
    if (collection == "added") desktop_->addLibraryFiles(urls);
    const auto cleanup = qScopeGuard([&] {
      for (const auto &path : paths) {
        if (desktop_->favoriteAssets().contains(path)) desktop_->toggleFavorite(path);
        if (desktop_->addedAssets().contains(path)) desktop_->removeLibraryFile(path);
      }
    });
    desktop_->navigate(media.path());
    QTRY_VERIFY(idle() && desktop_->directory() == media.path());
    auto *work = item("workspace");
    QVERIFY(work && QMetaObject::invokeMethod(work, "navigate", Q_ARG(QVariant, "browse")));
    auto *library = item("libraryWorkspace");
    QVERIFY(library && QMetaObject::invokeMethod(library, "choose", Q_ARG(QString, collection)));
    library->setProperty("listMode", list);
    QSignalSpy frame(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!frame.isEmpty());
    const auto card = [&](const QString &path) -> QQuickItem * {
      for (auto *entry : visualItems(library, "libraryCard"))
        if (entry->property("path").toString() == path) return entry;
      return nullptr;
    };
    const auto click = [&](const QString &path, Qt::KeyboardModifiers modifiers = {},
                           Qt::MouseButton button = Qt::LeftButton) {
      auto *entry = card(path);
      QVERIFY(entry);
      QTest::mouseClick(window_, button, modifiers, entry->mapToScene(entry->boundingRect().center()).toPoint());
    };
    QTRY_VERIFY(card(paths.first()) && card(paths.last()));
    const auto selected = [&] {
      const auto value = library->property("selectedPaths");
      return value.metaType() == QMetaType::fromType<QJSValue>() ? value.value<QJSValue>().toVariant().toStringList() : value.toStringList();
    };
    click(paths[0]);
    click(paths[2], Qt::ControlModifier);
    QTRY_COMPARE(selected().size(), 2);
    QVERIFY(selected().contains(paths[0]) && selected().contains(paths[2]));
    click(paths[2], Qt::ControlModifier);
    QCOMPARE(selected(), QStringList{paths[0]});
    if (collection == "directory") {
      click(paths[0]);
      click(paths[2], Qt::ShiftModifier);
      QCOMPARE(selected(), paths.mid(0, 3));
      QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
      QCOMPARE(selected(), paths);
    }
    click(paths[1]);
    click(paths[3], Qt::ControlModifier);
    click(paths[1], {}, Qt::RightButton);
    clickVisibleMenuItem("sourceMenuTrash");
    auto *dialog = window_->findChild<QObject *>("sourceFileDialog");
    QVERIFY(dialog);
    QTRY_VERIFY(dialog->property("opened").toBool());
    QCOMPARE(dialog->property("targets").value<QJSValue>().toVariant().toStringList().size(), 2);
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!dialog->property("visible").toBool());
    for (const auto &path : paths) QVERIFY(QFileInfo::exists(path));
    QTest::keyClick(window_, Qt::Key_Delete, Qt::AltModifier);
    QTest::keyClick(window_, list ? Qt::Key_Enter : Qt::Key_Return, list ? Qt::KeypadModifier : Qt::NoModifier);
    QTRY_VERIFY(!QFileInfo::exists(paths[1]) && !QFileInfo::exists(paths[3]));
    QVERIFY(QFileInfo::exists(paths[0]) && QFileInfo::exists(paths[2]));
    QTRY_VERIFY(!dialog->property("visible").toBool());
  }

  void sourceFileActionsInLibrary() {
    QTemporaryDir media(root_ + "/source-files-XXXXXX");
    QVERIFY(media.isValid());
    const auto png = media.filePath("原始.png");
    const auto renamed = media.filePath("新名字.png");
    const auto occupied = media.filePath("已存在.png");
    const auto model = media.filePath("立方体.obj");
    const auto video = media.filePath("clip.mp4");
    QVERIFY(QFile::copy(QFINDTESTDATA("fixtures/seek-clock.mp4"), video));
    QVERIFY(QFile::copy(small_ + "/唯一图片.png", png));
    QVERIFY(QFile::copy(png, occupied));
    QFile obj(model);
    QVERIFY(obj.open(QIODevice::WriteOnly));
    obj.write("o triangle\nv 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
    obj.close();
    desktop_->addLibraryFiles({QUrl::fromLocalFile(png)});
    desktop_->toggleFavorite(png);
    desktop_->openPath(png);
    QTRY_COMPARE(desktop_->asset().value("path").toString(), png);
    auto *work = item("workspace");
    QVERIFY(work);
    QVERIFY(QMetaObject::invokeMethod(work, "navigate", Q_ARG(QVariant, "browse")));
    auto *library = item("libraryWorkspace");
    QVERIFY(library);
    QVERIFY(QMetaObject::invokeMethod(library, "choose", Q_ARG(QString, "directory")));
    QTRY_VERIFY(idle());
    auto *dialog = window_->findChild<QObject *>("sourceFileDialog");
    QVERIFY(dialog);
    const auto card = [&](const QString &path) -> QQuickItem * {
      for (auto *entry : visualItems(library, "libraryCard"))
        if (entry->property("path").toString() == path) return entry;
      return nullptr;
    };
    const auto click = [&](QQuickItem *control, Qt::MouseButton button = Qt::LeftButton) {
      QVERIFY(control && control->isEnabled());
      QTest::mouseClick(window_, button, Qt::NoModifier,
                        control->mapToScene(control->boundingRect().center()).toPoint());
    };
    QTRY_VERIFY(card(png));
    click(card(png));
    QTest::keyClick(window_, Qt::Key_F2);
    QTRY_VERIFY(dialog->property("opened").toBool());
    QCOMPARE(dialog->property("sourcePath").toString(), png);
    auto *field = item("sourceFileName");
    QVERIFY(field);
    QTRY_COMPARE(field->property("selectedText").toString(), QString("原始"));
    field->setProperty("text", QFileInfo(occupied).fileName());
    QTest::keyClick(window_, Qt::Key_Return);
    QTRY_VERIFY(item("sourceFileProblem"));
    QVERIFY(QFileInfo::exists(png));
    QVERIFY(!desktop_->renameSourceFile(png, "../escape.png").isEmpty());
    QVERIFY(!desktop_->canManageSourceFile(media.path()));
    field->setProperty("text", QFileInfo(renamed).fileName());
    QTest::keyClick(window_, Qt::Key_Return);
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QTRY_COMPARE(desktop_->asset().value("path").toString(), renamed);
    QCOMPARE(work->property("currentPage").toString(), QString("browse"));
    QVERIFY(!QFileInfo::exists(png) && QFileInfo::exists(renamed));
    QVERIFY(desktop_->favoriteAssets().contains(renamed) && !desktop_->favoriteAssets().contains(png));
    QVERIFY(desktop_->addedAssets().contains(renamed) && !desktop_->addedAssets().contains(png));

    QTRY_VERIFY(card(renamed) && card(model));
    click(card(renamed));
    click(card(model), Qt::RightButton);
    clickVisibleMenuItem("sourceMenuTrash");
    QTRY_VERIFY(dialog->property("opened").toBool());
    QCOMPARE(dialog->property("sourcePath").toString(), model);
    click(item("sourceFileCancel"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QVERIFY(QFileInfo::exists(model));
    click(card(model));
    QTest::keyClick(window_, Qt::Key_Delete, Qt::AltModifier);
    QTRY_VERIFY(dialog->property("opened").toBool());
    QCOMPARE(dialog->property("sourcePath").toString(), model);
    click(item("sourceFileApply"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QTRY_VERIFY(!card(model));
    QVERIFY(!QFileInfo::exists(model));
    QVERIFY(QFileInfo::exists(renamed) && QFileInfo::exists(occupied));

    click(card(renamed));
    QTest::keyClick(window_, Qt::Key_Delete, Qt::AltModifier);
    QTRY_VERIFY(dialog->property("opened").toBool());
    click(item("sourceFileApply"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QVERIFY(!QFileInfo::exists(renamed));
    QVERIFY(!desktop_->favoriteAssets().contains(renamed) && !desktop_->addedAssets().contains(renamed));
    QVERIFY(QFileInfo::exists(occupied));
    QTRY_VERIFY(card(video));
    click(card(video));
    QTest::keyClick(window_, Qt::Key_F2);
    QTRY_VERIFY(dialog->property("opened").toBool());
    QCOMPARE(dialog->property("sourcePath").toString(), video);
    QVERIFY(item("sourceFileName"));
    item("sourceFileName")->setProperty("text", "renamed.mp4");
    QTest::keyClick(window_, Qt::Key_Return);
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QVERIFY(!QFileInfo::exists(video));
    QVERIFY(QFileInfo::exists(media.filePath("renamed.mp4")));
#ifdef Q_OS_WIN
    const QString component(85, 'x');
    const auto deep = media.filePath(QStringList{component, component, component}.join('/'));
    QVERIFY(QDir().mkpath(deep));
    const auto original = QDir(deep).filePath("original.png");
    const auto moved = QDir(deep).filePath("renamed.png");
    QVERIFY(original.size() > 260 && moved.size() > 260);
    QVERIFY(QFile::copy(occupied, original));
    const auto error = desktop_->renameSourceFile(original, "renamed.png");
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!QFileInfo::exists(original) && QFileInfo::exists(moved));
#endif
  }
  void archivePreview_data() {
    QTest::addColumn<QString>("format");
    QTest::addColumn<QString>("suffix");
    QTest::newRow("zip") << QString("zip") << QString("zip");
    QTest::newRow("zip-utf8") << QString("zip") << QString("zip");
    QTest::newRow("7z") << QString("7zip") << QString("7z");
    QTest::newRow("tar-gzip") << QString("pax") << QString("tar.gz");
  }
  void archivePreview() {
#if defined(Q_OS_WIN) && defined(FORMAVIEW_IMAGE_UI) &&                        \
    defined(FORMAVIEW_MODEL_UI)
    QFETCH(QString, format);
    QFETCH(QString, suffix);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString base = temp.filePath("内容");
    QVERIFY(QDir().mkpath(base + "/models"));
    QVERIFY(QDir().mkpath(base + "/textures"));
    QImage pixels(32, 16, QImage::Format_RGB32);
    pixels.fill(Qt::green);
    QVERIFY(pixels.save(base + "/textures/预览.png"));
    pixels.fill(Qt::blue);
    QVERIFY(pixels.save(base + "/models/预览.png"));
    QVERIFY(QFile::copy(QFINDTESTDATA("fixtures/seek-clock.mp4"),
                        base + "/video.mp4"));
    QFile original(QFINDTESTDATA("fixtures/direction-plane.gltf"));
    QVERIFY(original.open(QIODevice::ReadOnly));
    auto gltf = QJsonDocument::fromJson(original.readAll()).object();
    auto buffer = gltf["buffers"].toArray().first().toObject();
    const auto data = QByteArray::fromBase64(
        buffer["uri"].toString().section(',', 1).toLatin1());
    buffer["uri"] = "mesh.bin";
    gltf["buffers"] = QJsonArray{buffer};
    gltf["images"] = QJsonArray{QJsonObject {
      {"uri", "../textures/预览.png"}
    }};
    gltf["textures"] = QJsonArray{QJsonObject { {"source", 0} }};
    gltf["materials"] = QJsonArray{QJsonObject {
      { "pbrMetallicRoughness",
        QJsonObject {
          { "baseColorTexture",
            QJsonObject {
              {"index", 0}
            } }
        } }
    }};
    auto meshes = gltf["meshes"].toArray();
    auto mesh = meshes.first().toObject();
    auto primitives = mesh["primitives"].toArray();
    auto primitive = primitives.first().toObject();
    primitive["material"] = 0;
    primitives[0] = primitive;
    mesh["primitives"] = primitives;
    meshes[0] = mesh;
    gltf["meshes"] = meshes;
    QFile geometry(base + "/models/mesh.bin"),
        model(base + "/models/model.gltf");
    QVERIFY(geometry.open(QIODevice::WriteOnly));
    QCOMPARE(geometry.write(data), data.size());
    geometry.close();
    QVERIFY(model.open(QIODevice::WriteOnly));
    QVERIFY(model.write(QJsonDocument(gltf).toJson()) > 0);
    model.close();
    QVERIFY(QDir().mkpath(base + "/series/nested"));
    QVERIFY(QFile::copy(base + "/video.mp4", base + "/series/clip10.mp4"));
    QVERIFY(QFile::copy(base + "/textures/预览.png", base + "/series/clip2.png"));
    QVERIFY(QFile::copy(base + "/models/预览.png", base + "/series/nested/clip2.png"));
    const bool checkLargeVideo = QByteArray(QTest::currentDataTag()) == "zip";
    if (checkLargeVideo) {
      QFile padded(base + "/series/clip10.mp4");
      QVERIFY(padded.open(QIODevice::ReadWrite));
      QVERIFY(padded.resize(17 * 1024 * 1024));
    }
    QFile notes(base + "/series/clip3.txt");
    QVERIFY(notes.open(QIODevice::WriteOnly));
    notes.close();
    const auto path = temp.filePath("测试." + suffix);
    QStringList args{"-c", "--format", format};
    if (QByteArray(QTest::currentDataTag()) == "zip-utf8")
      args << "--options" << "zip:hdrcharset=UTF-8";
    if (suffix.endsWith("gz"))
      args << "-z";
    args << "-f" << path << "-C" << base;
    const bool implicitFolders = QByteArray(QTest::currentDataTag()) == "zip-utf8";
    if (implicitFolders) {
      // ZIP directory records are optional, including for nested folders.
      args << "models/mesh.bin" << "models/model.gltf" << "models/预览.png"
           << "textures/预览.png" << "video.mp4" << "series/clip10.mp4"
           << "series/clip3.txt" << "series/clip2.png" << "series/nested/clip2.png";
    } else {
      args << ".";
    }
    QCOMPARE(QProcess::execute(QDir::fromNativeSeparators(
                                   qEnvironmentVariable("SystemRoot")) +
                                   "/System32/tar.exe",
                               args),
             0);
    if (checkLargeVideo) {
      bool partial = false;
      auto scratch = ArchiveBrowser::thumbnailInput(path, "series/clip10.mp4", 32 << 20, {}, &partial);
      QVERIFY(scratch && partial);
      QCOMPARE(QFileInfo(scratch->filePath("series/clip10.mp4")).size(), 16 << 20);
      const auto scratchPath = scratch->path();
      scratch.reset();
      QVERIFY(!QFileInfo::exists(scratchPath));
    }
    auto *browser = qobject_cast<ArchiveBrowser *>(desktop_->archiveBrowser());
    auto *dialog = window_->findChild<QObject *>("archiveContents");
    QVERIFY(browser && dialog);
    auto click = [&](QQuickItem *button) {
      QTest::mouseClick(
          window_, Qt::LeftButton, Qt::NoModifier,
          button->mapToScene(button->boundingRect().center()).toPoint());
    };
    auto preview = [&](const QString &name) {
      QTRY_VERIFY(dialog->property("opened").toBool() && !browser->busy());
      QVERIFY2(browser->error().isEmpty(), qPrintable(browser->error()));
      QVERIFY2(browser->members().contains(name),
               qPrintable(browser->members().join(" | ")));
      auto *search = item("archiveSearch");
      QVERIFY(search);
      search->setProperty("text", name);
      QTRY_VERIFY(item("archiveEntry") &&
                  item("archiveEntry")->property("modelData").toString() ==
                      name);
      click(item("archiveEntry"));
      QTRY_VERIFY2_WITH_TIMEOUT(!dialog->property("visible").toBool(),
                                qPrintable(browser->error()), 10000);
      QTRY_COMPARE(desktop_->asset().value("archive").toString(), path);
      QTRY_VERIFY(
          desktop_->asset().value("path").toString().endsWith("/" + name));
      QVERIFY(!desktop_->canManageSourceFile(desktop_->asset().value("path").toString()));
    };
    auto reopen = [&] {
      QTRY_VERIFY(item("returnToArchive"));
      click(item("returnToArchive"));
    };
    desktop_->openUrls({QUrl::fromLocalFile(path)});
    QTRY_VERIFY(dialog->property("opened").toBool() && !browser->busy());
    const auto rowFor = [&](const QString &name) -> QQuickItem * {
      for (auto *row : visualItems(window_->contentItem(), "archiveEntry"))
        if (row->property("modelData").toString() == name) return row;
      return nullptr;
    };
    QTRY_VERIFY(rowFor("series/"));
    if (implicitFolders) QVERIFY(!browser->members().contains("series/"));
    QVERIFY(!browser->rows().contains("series/clip2.png"));
    click(rowFor("series/"));
    QTRY_VERIFY(rowFor("series/nested/"));
    QVERIFY(!browser->rows().contains("series/nested/clip2.png"));
    click(rowFor("series/nested/"));
    QTRY_VERIFY(browser->rows().contains("series/nested/clip2.png"));
    click(rowFor("series/"));
    QTRY_VERIFY(!browser->rows().contains("series/nested/clip2.png"));
    auto *searchBox = item("archiveSearch");
    QVERIFY(searchBox);
    searchBox->setProperty("text", "nested/clip2");
    QTRY_COMPARE(browser->rows(), QStringList{"series/nested/clip2.png"});
    searchBox->setProperty("text", "");
    QTRY_VERIFY(!browser->rows().contains("series/nested/clip2.png"));
    click(rowFor("series/"));
    QTRY_VERIFY(browser->rows().contains("series/nested/clip2.png"));
    auto thumbReady = [&](const QString &name) {
      auto *entry = rowFor(name);
      if (!entry) return false;
      const auto thumbs = visualItems(entry, "archiveThumbnail");
      return !thumbs.isEmpty() && thumbs.front()->property("status").toInt() == 1;
    };
    QTRY_VERIFY_WITH_TIMEOUT(thumbReady("series/clip2.png"), 10000);
#ifdef FORMAVIEW_VIDEO_THUMBNAILS
    QTRY_VERIFY_WITH_TIMEOUT(thumbReady("series/clip10.mp4"), 10000);
#endif
    preview("series/clip2.png");
    const auto clip = desktop_->asset()["path"].toString();
    QCOMPARE(browser->adjacent(clip, -1), QString{});
    QCOMPARE(browser->adjacent(clip, 1), QString("series/clip10.mp4"));
    QTRY_VERIFY(item("archiveNext") && item("archiveNext")->isEnabled());
    QVERIFY(!item("archivePrevious")->isEnabled());
    if (checkLargeVideo) {
      // Browsing another archive must not change an open preview's siblings.
      desktop_->openPath(QFINDTESTDATA("fixtures/preview-stored.rar"));
      QTRY_VERIFY(dialog->property("opened").toBool() && !browser->busy());
      QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
      QTRY_VERIFY(!dialog->property("visible").toBool());
    }
    click(item("archiveNext"));
    QTRY_VERIFY(desktop_->asset()["path"].toString().endsWith("/series/clip10.mp4"));
    QTRY_VERIFY(item("videoSession") && qobject_cast<VideoSession *>(item("videoSession"))->status()["duration"].toDouble() > 3.);
    QVERIFY(!dialog->property("visible").toBool());
    QVERIFY(!item("archiveNext")->isEnabled());
    click(item("archivePrevious"));
    QTRY_COMPARE(desktop_->asset()["path"].toString(), clip);
    QTRY_VERIFY(!item("videoSession"));
    reopen();
    preview("textures/预览.png");
    const auto first = desktop_->asset().value("path").toString();
    auto *image = qobject_cast<ImageSession *>(desktop_->image());
    QTRY_VERIFY(image->available() && image->path() == first);
    QCOMPARE(QImage(first).pixelColor(0, 0), QColor(Qt::green));
    QVERIFY(
        !QFileInfo::exists(QFileInfo(first).dir().filePath("../video.mp4")));
    reopen();
    preview("models/预览.png");
    QCOMPARE(
        QImage(desktop_->asset().value("path").toString()).pixelColor(0, 0),
        QColor(Qt::blue));
    reopen();
    preview("models/model.gltf");
    auto *scene = qobject_cast<ModelSession *>(desktop_->model());
    QTRY_VERIFY_WITH_TIMEOUT(scene->available() && scene->frame(), 10000);
    const auto hasGreenTexture = [&] {
      const auto pose = scene->frame();
      // GPU poses refer to the resident geometry that owns the draw textures.
      const auto frame = pose && pose->geometry ? pose->geometry : pose;
      return frame &&
             std::any_of(frame->textures.begin(), frame->textures.end(),
                         [](const auto &texture) {
                           return texture && texture->width == 32 &&
                                  texture->height == 16 &&
                                  texture->rgba.size() >= 4 &&
                                  texture->rgba[0] < .01F &&
                                  texture->rgba[1] > .99F &&
                                  texture->rgba[2] < .01F;
                         });
    };
    QTRY_VERIFY2(hasGreenTexture(), qPrintable(QString::fromUtf8(
        QJsonDocument::fromVariant(scene->resources()).toJson(QJsonDocument::Compact))
        + " " + scene->warnings().join(" | ")));
    const auto folder = QFileInfo(scene->path()).dir();
    QVERIFY(!QFileInfo::exists(folder.filePath("预览.png")));
    QCOMPARE(QImage(folder.filePath("../textures/预览.png")).pixelColor(0, 0),
             QColor(Qt::green));
    QFile copied(folder.filePath("mesh.bin"));
    QVERIFY(copied.open(QIODevice::ReadOnly));
    QCOMPARE(copied.readAll(), data);
    reopen();
    preview("video.mp4");
    QTRY_VERIFY(item("videoSession"));
    auto *video = qobject_cast<VideoSession *>(item("videoSession"));
    QTRY_VERIFY_WITH_TIMEOUT(video->status().value("duration").toDouble() > 3.,
                             10000);
    video->setOption("pause", "yes");
    video->seek(2., false);
    QTRY_VERIFY(!video->seekPending() &&
                std::abs(video->status().value("time-pos").toDouble() - 2.) <
                    .25);
    QCOMPARE(desktop_->videos()->rowCount(), 1);
    reopen();
    preview("textures/预览.png");
    QCOMPARE(desktop_->asset().value("path").toString(), first);
    QVERIFY(QMetaObject::invokeMethod(item("workspace"), "closeAssetTab",
                                      Q_ARG(QString, first)));
    QTRY_VERIFY(!QFileInfo::exists(first));
    desktop_->clearAsset();
#else
    QSKIP("Requires Windows archive writer and media preview components");
#endif
  }
  void archiveRarAndInvalidInput() {
#ifdef Q_OS_WIN
    QTemporaryDir folder;
    const auto damaged = folder.filePath("broken.zip");
    QFile broken(damaged);
    QVERIFY(broken.open(QIODevice::WriteOnly));
    broken.write("not an archive");
    broken.close();
    ArchiveBrowser browser;
    QSignalSpy ready(&browser, &ArchiveBrowser::ready);
    browser.open(damaged);
    QTRY_VERIFY(!browser.busy());
    QVERIFY(!browser.error().isEmpty());
    QVERIFY(browser.members().isEmpty());
    const auto rar = QFINDTESTDATA("fixtures/preview-stored.rar");
    QVERIFY(!rar.isEmpty());
    browser.open(damaged);
    browser.open(rar);
    QTRY_VERIFY(!browser.busy());
    QVERIFY2(browser.error().isEmpty(), qPrintable(browser.error()));
    QCOMPARE(browser.members(), QStringList{"preview.bmp"});
    browser.preview("preview.bmp");
    QTRY_COMPARE(ready.count(), 1);
    const auto path = ready.first().first().toString();
    QCOMPARE(QImage(path).pixelColor(0, 0), QColor(43, 131, 207));
    browser.release(path);
    QVERIFY(!QFileInfo::exists(path));
#else
    QSKIP("Windows inbox archive reader");
#endif
  }
  void videoPlaylistFollowsPlaybackFolder() {
    QTemporaryDir media(root_ + "/video-playlist-XXXXXX");
    QVERIFY(media.isValid());
    const auto base = QDir::fromNativeSeparators(media.path());
    const auto clips = base + "/clips";
    const auto other = base + "/other";
    QVERIFY(QDir().mkpath(clips));
    QVERIFY(QDir().mkpath(other));
    const auto first = clips + "/Episode 2.mp4";
    const auto second = clips + "/Episode 10.mkv";
    const auto external = other + "/Preview.webm";
    const auto recording = other + "/Recording.FLV";
    for (const auto &path : {first, second, external, recording, clips + "/reference.png"}) {
      QFile file(path);
      QVERIFY(file.open(QIODevice::WriteOnly));
      QVERIFY(file.write("file model fixture") > 0);
    }
    Desktop desktop;
    auto *list = desktop.videos();
    desktop.openPath(first);
    QTRY_COMPARE(desktop.asset().value("path").toString(), first);
    QTRY_COMPARE(list->rowCount(), 2);
    QCOMPARE(list->index(0, 0).data(FileList::Path).toString(), first);
    QCOMPARE(list->index(1, 0).data(FileList::Path).toString(), second);

    desktop.filter("reference", 1, 1);
    QTRY_VERIFY(!desktop.busy());
    QCOMPARE(desktop.count(), 1);
    QCOMPARE(list->rowCount(), 2);
    desktop.navigate(other);
    QTRY_VERIFY(!desktop.busy() && desktop.directory() == other);
    QCOMPARE(list->rowCount(), 2);
    desktop.adjacentVideo(1);
    QTRY_COMPARE(desktop.asset().value("path").toString(), second);
    desktop.openPath(external);
    QTRY_COMPARE(list->rowCount(), 2);
    QTRY_COMPARE(list->index(0, 0).data(FileList::Path).toString(), external);
    desktop.adjacentVideo(1);
    QTRY_COMPARE(desktop.asset().value("path").toString(), recording);
    QCOMPARE(desktop.asset().value("kind").toString(), QStringLiteral("video"));
    desktop.clearAsset();
    QCOMPARE(list->rowCount(), 0);
  }
  void videoViewportAndSeekKeys() {
    QTemporaryDir media(root_ + "/video-controls-XXXXXX");
    QVERIFY(media.isValid());
    // A one-minute, 2 fps H.264 testsrc2 clip with no audio.
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    const auto first = media.filePath("01.mp4");
    QVERIFY(QFile::copy(clip, first));
    QVERIFY(QFile::copy(clip, media.filePath("02.mp4")));
    const auto originalSize = window_->size();
    const auto restore = qScopeGuard([&] {
      desktop_->clearAsset();
      window_->resize(originalSize);
    });
    window_->resize(1280, 800);
    desktop_->openPath(first);
    QTRY_COMPARE(desktop_->videos()->rowCount(), 2);
    QTRY_VERIFY(item("videoViewport") && item("videoGlassControls") && item("videoPlaylist"));
    auto *surface = item("videoViewport");
    auto *controls = item("videoGlassControls");
    auto *playlist = item("videoPlaylist");
    QTRY_VERIFY(playlist->isVisible() && playlist->width() > 0 && controls->width() > 0);
    const auto bar = controls->mapRectToScene(controls->boundingRect());
    QVERIFY(surface->mapRectToScene(surface->boundingRect()).contains(bar));
    QVERIFY(!bar.intersects(playlist->mapRectToScene(playlist->boundingRect())));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Playback assertions require the optional libmpv runtime");
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("duration").toDouble() == 60.0, 10000);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    session->seek(10, false);
    const auto position = [&] { return session->status().value("time-pos", -1).toDouble(); };
    QTRY_COMPARE(position(), 10.0);
    surface->forceActiveFocus();
    for (int i = 0; i < 3; ++i)
      QTest::keyClick(window_, Qt::Key_Right);
    QTRY_COMPARE(position(), 25.0);
    QTest::keyClick(window_, Qt::Key_Left);
    QTest::keyClick(window_, Qt::Key_Left);
    QTest::keyClick(window_, Qt::Key_Right);
    QTRY_COMPARE(position(), 20.0);
    session->setOption("volume", 50.);
    session->setOption("speed", 1.);
    QTest::keyClick(window_, Qt::Key_Up);
    QTest::keyClick(window_, Qt::Key_Up);
    QTest::keyClick(window_, Qt::Key_Down);
    QTest::keyClick(window_, Qt::Key_BracketRight);
    QTest::keyClick(window_, Qt::Key_BracketRight);
    QTest::keyClick(window_, Qt::Key_BracketLeft);
    // Let observed properties and async readbacks arrive in the same event loop.
    QTest::qWait(180);
    QCOMPARE(session->status().value("volume").toDouble(), 55.);
    QCOMPARE(session->status().value("speed").toDouble(), 1.1);
    const auto revision = desktop_->sessionRevision();
    auto *workspace = item("workspace");
    QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, "browse")));
    QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, "assets")));
    QCOMPARE(qobject_cast<VideoSession *>(item("videoSession")), session);
    QCOMPARE(desktop_->sessionRevision(), revision);
    QCOMPARE(position(), 20.0);
    QVERIFY(session->status().value("pause").toBool());
  }
  void videoPlaylistAutoplayAndShortcuts() {
    QTemporaryDir media(root_ + "/video-queue-XXXXXX");
    QVERIFY(media.isValid());
    const auto first = media.filePath("01.mp4"), last = media.filePath("02.mp4");
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    QVERIFY(QFile::copy(clip, first));
    QVERIFY(QFile::copy(clip, last));
    auto *prefs = engine_->singletonInstance<QObject *>("FormaView.TestUI", "VideoPreferences");
    QVERIFY(prefs);
    const auto saved = prefs->property("autoPlayNext");
    const auto savedLoop = prefs->property("loopPlaylist");
    const auto restore = qScopeGuard([&] {
      prefs->setProperty("autoPlayNext", saved);
      prefs->setProperty("loopPlaylist", savedLoop);
      desktop_->clearAsset();
    });
    prefs->setProperty("autoPlayNext", false);
    prefs->setProperty("loopPlaylist", false);
    desktop_->openPath(first);
    QTRY_COMPARE(desktop_->videos()->rowCount(), 2);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Playback assertions require the optional libmpv runtime");
    auto finish = [&] {
      QTRY_COMPARE_WITH_TIMEOUT(session->status().value("duration").toDouble(), 60., 10000);
      session->setOption("pause", "yes");
      QTRY_VERIFY(session->status().value("pause").toBool());
      session->seek(58., false);
      QTRY_VERIFY(!session->seekPending() && session->status().value("time-pos").toDouble() == 58.);
      session->setOption("pause", "no");
    };
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("eof-reached").toBool(), 8000);
    QCOMPARE(session->source(), first);
    auto *settings = window_->findChild<QObject *>("videoPlaybackSettings");
    QVERIFY(settings && QMetaObject::invokeMethod(settings, "open"));
    auto *autoplay = settings->findChild<QObject *>("videoAutoPlayNext");
    QVERIFY(autoplay && QMetaObject::invokeMethod(autoplay, "click"));
    QCOMPARE(prefs->property("autoPlayNext").toBool(), true);
    QVERIFY(QMetaObject::invokeMethod(settings, "close"));
    QTRY_VERIFY(session->property("playbackKeysEnabled").toBool());
    QTest::keyClick(window_, Qt::Key_Down, Qt::AltModifier);
    QTRY_COMPARE(session->source(), last);
    QTest::keyClick(window_, Qt::Key_Up, Qt::AltModifier);
    QTRY_COMPARE(session->source(), first);
    QTRY_COMPARE_WITH_TIMEOUT(session->status().value("duration").toDouble(), 60., 10000);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    QSignalSpy completed(session, &VideoSession::playbackFinished);
    session->seek(60., false);
    QTRY_VERIFY(session->status().value("eof-reached").toBool() ||
                session->status().value("time-pos").toDouble() >= 59.5);
    QCOMPARE(completed.count(), 0);
    QCOMPARE(session->source(), first);
    session->setOption("loop-file", "inf");
    QTRY_COMPARE(session->status().value("loop-file").toString(), QString("inf"));
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("time-pos").toDouble() < 3., 8000);
    QCOMPARE(session->source(), first);
    session->setOption("loop-file", "no");
    finish();
    QTRY_COMPARE_WITH_TIMEOUT(session->source(), last, 8000);
    QTRY_VERIFY(session->status().value("time-pos").toDouble() > 0 && !session->status().value("pause").toBool());
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("eof-reached").toBool(), 8000);
    QCOMPARE(session->source(), last);
    QTest::keyClick(window_, Qt::Key_Space);
    QTRY_VERIFY(!session->status().value("eof-reached").toBool() && session->status().value("time-pos").toDouble() < 3.);

    prefs->setProperty("autoPlayNext", false);
    QVERIFY(QMetaObject::invokeMethod(settings, "open"));
    auto *repeat = settings->findChild<QObject *>("videoLoopPlaylist");
    QVERIFY(repeat && QMetaObject::invokeMethod(repeat, "click"));
    QCOMPARE(prefs->property("loopPlaylist").toBool(), true);
    QVERIFY(autoplay->property("checked").toBool());
    QVERIFY(!autoplay->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(settings, "close"));

    session->setOption("loop-file", "inf");
    QTRY_COMPARE(session->status().value("loop-file").toString(), QString("inf"));
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("time-pos").toDouble() < 3., 8000);
    QCOMPARE(session->source(), last);
    session->setOption("loop-file", "no");
    finish();
    QTRY_COMPARE_WITH_TIMEOUT(session->source(), first, 8000);
    QTRY_VERIFY(session->status().value("time-pos").toDouble() > 0 && !session->status().value("pause").toBool());
    finish();
    QTRY_COMPARE_WITH_TIMEOUT(session->source(), last, 8000);

    desktop_->removePlaylistVideo(first);
    QCOMPARE(desktop_->videos()->rowCount(), 1);
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("time-pos").toDouble() < 3. &&
                             !session->status().value("pause").toBool(), 8000);
    QCOMPARE(session->source(), last);
    QVERIFY(QMetaObject::invokeMethod(settings, "open"));
    QVERIFY(QMetaObject::invokeMethod(repeat, "click"));
    QVERIFY(!prefs->property("loopPlaylist").toBool());
    QVERIFY(!autoplay->property("checked").toBool());
    QVERIFY(QMetaObject::invokeMethod(settings, "close"));
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("eof-reached").toBool(), 8000);
  }
  void videoPlaybackModeButton() {
    QTemporaryDir media(root_ + "/playback-mode-XXXXXX");
    QVERIFY(media.isValid());
    const auto first = media.filePath("01.mp4"), last = media.filePath("02.mp4");
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    QVERIFY(QFile::copy(clip, first));
    QVERIFY(QFile::copy(clip, last));
    auto *prefs = engine_->singletonInstance<QObject *>("FormaView.TestUI", "VideoPreferences");
    QVERIFY(prefs);
    const auto savedAuto = prefs->property("autoPlayNext"), savedList = prefs->property("loopPlaylist");
    const auto originalSize = window_->size();
    const auto restore = qScopeGuard([&] {
      desktop_->clearAsset();
      prefs->setProperty("autoPlayNext", savedAuto);
      prefs->setProperty("loopPlaylist", savedList);
      window_->resize(originalSize);
    });
    prefs->setProperty("autoPlayNext", false);
    prefs->setProperty("loopPlaylist", false);
    window_->resize(1280, 800);
    desktop_->openPath(first);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    auto *pane = item("videoPlayerPane");
    QVERIFY(session && pane);
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Playback assertions require the optional libmpv runtime");
    const auto click = [&](const char *name) {
      QVERIFY(QMetaObject::invokeMethod(pane, "revealControls"));
      QSignalSpy rendered(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QVERIFY(rendered.wait(3000));
      auto *control = item(name);
      QVERIFY2(control && control->isEnabled(), name);
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        control->mapToScene(control->boundingRect().center()).toPoint());
    };
    const auto icon = [&](const QString &expected) {
      QVERIFY(QMetaObject::invokeMethod(pane, "revealControls"));
      QTRY_VERIFY(item("videoPlaybackModeButton"));
      QCOMPARE(item("videoPlaybackModeButton")->property("iconName").toString(), "playback-" + expected);
      QVERIFY(QFile::exists(":/formaview/icons/normal/playback-" + expected + ".svg"));
    };
    const auto finish = [&] {
      QTRY_COMPARE_WITH_TIMEOUT(session->status().value("duration").toDouble(), 60., 10000);
      session->setOption("pause", "yes");
      QTRY_VERIFY(session->status().value("pause").toBool());
      session->seek(58., false);
      QTRY_VERIFY(!session->seekPending() && session->status().value("time-pos").toDouble() == 58.);
      session->setOption("pause", "no");
    };
    QTRY_COMPARE_WITH_TIMEOUT(session->status().value("duration").toDouble(), 60., 10000);
    icon("stop-at-end");
    click("videoPlaybackModeButton");
    icon("sequential");
    finish();
    QTRY_COMPARE_WITH_TIMEOUT(session->source(), last, 8000);
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("eof-reached").toBool(), 8000);
    QCOMPARE(session->source(), last);
    click("videoFullscreenButton");
    QTRY_COMPARE(window_->visibility(), QWindow::FullScreen);
    click("videoLayoutToggle");
    QTRY_VERIFY(pane->property("simple").toBool());
    icon("sequential");
    click("videoPlaybackModeButton");
    icon("repeat-list");
    finish();
    QTRY_COMPARE_WITH_TIMEOUT(session->source(), first, 8000);
    click("videoPlaybackModeButton");
    icon("repeat-one");
    QTRY_COMPARE(session->status().value("loop-file").toString(), QString("inf"));
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("time-pos").toDouble() < 3., 8000);
    QCOMPARE(session->source(), first);
    click("videoLayoutToggle");
    click("videoFullscreenButton");
    QTest::keyClick(window_, Qt::Key_Down, Qt::AltModifier);
    QTRY_COMPARE(session->source(), last);
    QTRY_COMPARE(session->status().value("loop-file").toString(), QString("inf"));
    icon("repeat-one");
    click("videoPlaybackModeButton");
    icon("sequential");
    finish();
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("eof-reached").toBool(), 8000);
    QCOMPARE(session->source(), last);
  }
  void videoReplayAndSpaceAfterControlClick() {
    QTemporaryDir media(root_ + "/video-replay-XXXXXX");
    QVERIFY(media.isValid());
    const auto path = media.filePath("only.mp4");
    QVERIFY(QFile::copy(QFINDTESTDATA("fixtures/seek-clock.mp4"), path));
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] {
      desktop_->clearAsset();
      window_->resize(original);
    });
    window_->resize(1500, 800);
    desktop_->openPath(path);
    QTRY_COMPARE(desktop_->videos()->rowCount(), 1);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Playback assertions require the optional libmpv runtime");
    QTRY_COMPARE_WITH_TIMEOUT(session->status().value("duration").toDouble(), 60., 10000);
    const auto state = [&](const char *key) { return session->status().value(key).toBool(); };
    session->setOption("pause", "yes");
    QTRY_VERIFY(state("pause"));
    session->seek(58., false);
    QTRY_VERIFY(!session->seekPending() && session->status().value("time-pos").toDouble() == 58.);
    session->setOption("pause", "no");
    QTRY_VERIFY(!state("pause"));
    QTRY_VERIFY2_WITH_TIMEOUT(state("eof-reached"),
        qPrintable(QString("position=%1 paused=%2 loop=%3").arg(session->status().value("time-pos").toDouble())
                   .arg(state("pause")).arg(session->status().value("loop-file").toString())), 8000);
    if (!window_->flags().testFlag(Qt::WindowDoesNotAcceptFocus)) {
      window_->requestActivate();
      QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
    }
    QCOMPARE(window_->property("frostDepth").toInt(), 0);
    QTest::keyClick(window_, Qt::Key_Space);
    QTRY_VERIFY(!state("pause") && !state("eof-reached") &&
                session->status().value("time-pos").toDouble() > 0. &&
                session->status().value("time-pos").toDouble() < 5.);
    const auto click = [&](QQuickItem *control) {
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        control->mapToScene(control->boundingRect().center()).toPoint());
    };
    auto *pane = item("videoPlayerPane");
    QVERIFY(pane && QMetaObject::invokeMethod(pane, "revealControls"));
    auto *mute = item("videoMuteButton");
    QVERIFY(mute);
    const bool muted = state("mute");
    click(mute);
    QTRY_COMPARE(state("mute"), !muted);
    QTest::keyClick(window_, Qt::Key_Space);
    QTRY_VERIFY(state("pause"));
    QCOMPARE(state("mute"), !muted);
    QTest::keyClick(window_, Qt::Key_Space);
    QTRY_VERIFY(!state("pause"));
    QCOMPARE(state("mute"), !muted);
    auto *surface = item("videoViewport");
    QVERIFY(surface);
    surface->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_G, Qt::ControlModifier);
    QTRY_VERIFY(window_->property("frostDepth").toInt() > 0);
    QVERIFY(!session->property("playbackKeysEnabled").toBool());
    QTest::keyClick(window_, Qt::Key_Space);
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(session->property("playbackKeysEnabled").toBool());
    QVERIFY(!state("pause"));
  }
  void videoRateClicksAndClipExport() {
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(original); });
    window_->resize(1400, 800);
    const auto source = QFINDTESTDATA("fixtures/seek-clock.mp4");
    desktop_->openPath(source);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    QTRY_COMPARE(session->status().value("duration").toDouble(), 60.);
    auto *pane = item("videoPlayerPane");
    QMetaObject::invokeMethod(pane, "revealControls");
    auto *trigger = item("videoRateButton");
    QVERIFY(trigger && trigger->isVisible());
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      trigger->mapToScene(trigger->boundingRect().center()).toPoint());
    auto *popup = window_->findChild<QObject *>("videoRateMenu");
    QVERIFY(popup);
    QTRY_VERIFY(popup->property("opened").toBool());
    auto *column = popup->property("contentItem").value<QQuickItem *>();
    QVERIFY(column && column->childItems().size() == 3);
    auto clickRate = [&](int row) {
      auto *entry = column->childItems().at(row);
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        entry->mapToScene(entry->boundingRect().center()).toPoint());
    };
    clickRate(0);
    clickRate(0);
    QTRY_COMPARE(session->status().value("speed").toDouble(), 1.2);
    clickRate(1);
    QTRY_COMPARE(session->status().value("speed").toDouble(), 1.1);
    QVERIFY(popup->property("opened").toBool());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!popup->property("visible").toBool());
    if (!session->clipExportAvailable()) QSKIP("Requires the FFmpeg runtime");
    auto *action = window_->findChild<QObject *>("videoExportClipAction");
    QVERIFY(action && !action->property("enabled").toBool());
    session->loop(6.25, 8.);
    QTRY_VERIFY(action->property("enabled").toBool());
    QSignalSpy done(session, &VideoSession::clipExportFinished);
    const auto exportTo = [&](const QString &path, double a, double b) {
      done.clear();
      session->exportClip(QUrl::fromLocalFile(path), a, b);
      QVERIFY(session->clipExporting());
      QTRY_COMPARE(done.size(), 1);
      QVERIFY(!session->clipExporting());
    };
    exportTo(root_ + "/AB片段.mp4", 6.25, 8.);
    QVERIFY2(done.first()[3].toString().isEmpty(), qPrintable(done.first()[3].toString()));
    QCOMPARE(done.first()[1].toDouble(), 6.5);
    // The 7.5 s B-frame references the excluded 9 s picture.
    QCOMPARE(done.first()[2].toDouble(), 7.5);
    exportTo(source, 6.25, 8.);
    QVERIFY(!done.first()[3].toString().isEmpty());
    desktop_->openPath(QFINDTESTDATA("fixtures/audio-choice.mkv"));
    QTRY_COMPARE(session->tracks().size(), 3);
    exportTo(root_ + "/双音轨片段.mkv", 0., 4.);
    QVERIFY2(done.first()[3].toString().isEmpty(), qPrintable(done.first()[3].toString()));
    desktop_->openPath(root_ + "/双音轨片段.mkv");
    QTRY_VERIFY(session->status().value("duration").toDouble() > 3.8 &&
                session->status().value("duration").toDouble() < 4.1);
    QTRY_COMPARE(session->tracks().size(), 3);
    desktop_->openPath(QFINDTESTDATA("fixtures/subtitle-choice.mkv"));
    QTRY_COMPARE(session->tracks().value(1).toMap().value("type").toString(), QString("sub"));
    const auto protectedPath = root_ + "/existing.mp4";
    QFile existing(protectedPath);
    QVERIFY(existing.open(QIODevice::WriteOnly));
    existing.write("keep");
    existing.close();
    exportTo(protectedPath, 1., 3.);
    QVERIFY(!done.first()[3].toString().isEmpty()); // MP4 cannot remux SubRip.
    QVERIFY(existing.open(QIODevice::ReadOnly));
    QCOMPARE(existing.readAll(), QByteArray("keep"));
  }
  void preciseClipExportWithAudioAndSubtitles_data() {
    QTest::addColumn<bool>("compact");
    QTest::newRow("lossless-mkv") << false;
    QTest::newRow("compact-mp4") << true;
  }
  void preciseClipExportWithAudioAndSubtitles() {
    QFETCH(bool, compact);
    const auto sample = qEnvironmentVariable("FORMAVIEW_PRECISE_TEST_VIDEO");
    const auto source = sample.isEmpty() ? QFINDTESTDATA("fixtures/precise-boundaries.mkv") : sample;
    const double first = sample.isEmpty() ? .83 : qEnvironmentVariable("FORMAVIEW_PRECISE_TEST_A").toDouble();
    const double last = sample.isEmpty() ? 1.77 : qEnvironmentVariable("FORMAVIEW_PRECISE_TEST_B").toDouble();
    const auto output = root_ + (compact ? "/precise-test.mp4" : "/precise-test.mkv");
    desktop_->openPath(source);
    auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    if (!session->clipExportAvailable()) QSKIP("Requires FFmpeg");
    QTRY_VERIFY(session->tracks().size() >= 3);
    session->setOption("pause", "yes");
    auto *action = window_->findChild<QObject *>(compact ? "videoExportCompactClipAction" : "videoExportPreciseClipAction");
    auto *picker = window_->findChild<QObject *>("videoExportClipDialog");
    QVERIFY(action && picker && !action->property("enabled").toBool());
    session->loop(first, last);
    QTRY_VERIFY(action->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(action, "triggered"));
    QTRY_VERIFY(picker->property("visible").toBool());
    QVERIFY(picker->property("precise").toBool());
    QVERIFY(picker->property("nameFilters").toStringList().join(' ').contains(compact ? "*.mp4" : "*.mkv"));
    QCOMPARE(picker->property("first").toDouble(), first);
    QCOMPARE(picker->property("last").toDouble(), last);
    QVERIFY(picker->property("selectedFile").toUrl().toLocalFile().endsWith(compact ? "-AB-precise.mp4" : "-AB-precise.mkv"));
    QSignalSpy done(session, &VideoSession::clipExportFinished);
#ifdef Q_OS_WIN
    QTRY_VERIFY_WITH_TIMEOUT(nativeDialog(), 10000);
    const HWND dialog = nativeDialog();
    const auto fileNameEdit = [&] {
      HWND edit = nullptr;
      EnumChildWindows(dialog, [](HWND h, LPARAM data) -> BOOL {
        wchar_t name[32]{};
        GetClassNameW(h, name, 32);
        if (IsWindowVisible(h) && _wcsicmp(name, L"Edit") == 0 && GetDlgCtrlID(h) == 1001) {
          *reinterpret_cast<HWND *>(data) = h;
          return FALSE;
        }
        return TRUE;
      }, reinterpret_cast<LPARAM>(&edit));
      return edit;
    };
    QTRY_VERIFY_WITH_TIMEOUT(fileNameEdit(), 10000);
    const auto nativePath = QDir::toNativeSeparators(compact ? output.chopped(4) : output).toStdWString();
    QVERIFY(SetWindowTextW(fileNameEdit(), nativePath.c_str()));
    QVERIFY(PostMessageW(dialog, WM_COMMAND, IDOK, 0));
#else
    QVERIFY(picker->setProperty("selectedFile", QUrl::fromLocalFile(output)));
    QVERIFY(QMetaObject::invokeMethod(picker, "accept"));
#endif
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 180000);
    QVERIFY2(done.first()[3].toString().isEmpty(), qPrintable(done.first()[3].toString()));
    if (sample.isEmpty()) {
      QCOMPARE(done.first()[1].toDouble(), .8);
      QCOMPARE(done.first()[2].toDouble(), 1.8);
      // Independently decode the fixture and the saved MKV when the test host has FFmpeg.
      const auto ffmpeg = QStandardPaths::findExecutable("ffmpeg");
      if (!ffmpeg.isEmpty()) {
        const auto decoded = [&](const QString &file, const QStringList &args) -> QByteArray {
          QProcess process;
          process.start(ffmpeg, QStringList{"-nostdin", "-v", "error", "-i", file} + args + QStringList{"-"});
          if (!process.waitForFinished(15000) || process.exitCode() != 0) return {};
          return process.readAllStandardOutput();
        };
        const auto frames = decoded(source, {"-map", "0:v:0", "-vf", "trim=start=0.8:end=1.8",
                                              "-fps_mode", "passthrough", "-f", "rawvideo"});
        QVERIFY(!frames.isEmpty());
        const auto pictures = decoded(output, {"-map", "0:v:0", "-fps_mode", "passthrough", "-f", "rawvideo"});
        if (compact) {
          QCOMPARE(pictures.size(), frames.size());
          // Compare each decoded picture to its own original, including the two boundary frames.
          const int frameBytes = frames.size() / 10;
          for (int pos = 0; pos < frames.size(); pos += frameBytes) {
            qint64 error = 0;
            for (int i = pos; i < pos + frameBytes; ++i)
              error += std::abs(int(uchar(pictures[i])) - int(uchar(frames[i])));
            QVERIFY(error < 5LL * frameBytes);
          }
        } else QCOMPARE(pictures, frames);
        const auto samples = decoded(source, {"-map", "0:a:0", "-af", "atrim=start_sample=38400:end_sample=86400",
                                               "-f", "f32le"});
        QCOMPARE(samples.size(), 48000 * 4);
        const auto sound = decoded(output, {"-map", "0:a:0", "-f", "f32le"});
        if (compact) {
          // AAC decoders can expose padding in the last access unit.
          QVERIFY(sound.size() >= samples.size() && sound.size() < samples.size() + 1024 * 4);
          double signal = 0, noise = 0;
          for (int i = 0; i < samples.size(); i += sizeof(float)) {
            float reference, encoded;
            std::memcpy(&reference, samples.constData() + i, sizeof(float));
            std::memcpy(&encoded, sound.constData() + i, sizeof(float));
            signal += double(reference) * reference;
            noise += (encoded - reference) * (encoded - reference);
          }
          QVERIFY(signal > 20 * noise);
        } else QCOMPARE(sound, samples);
        const auto cues = decoded(output, {"-map", "0:s:0", "-f", "srt"});
        QVERIFY(cues.contains("00:00:00,000 --> 00:00:00,450"));
        QVERIFY(cues.contains("00:00:00,700 --> 00:00:01,000"));
      }
    }
    const int tracks = session->tracks().size();
    desktop_->openPath(output);
    QTRY_VERIFY(session->status().value("duration").toDouble() > 0 &&
                session->status().value("duration").toDouble() < last - first + .3);
    QTRY_COMPARE(session->tracks().size(), tracks);
  }
  void videoLoopShortcutSettings() {
    QTemporaryDir media(root_ + "/video-loop-XXXXXX");
    QVERIFY(media.isValid());
    const auto path = media.filePath("loop.mp4");
    QVERIFY(QFile::copy(QFINDTESTDATA("fixtures/seek-clock.mp4"), path));
    desktop_->openPath(path);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    auto *pane = item("videoPlayerPane");
    QVERIFY(session && pane);
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Requires libmpv");
    QTRY_COMPARE(session->status().value("duration").toDouble(), 60.);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    session->seek(10., false);
    QTRY_COMPARE(pane->property("position").toDouble(), 10.);
    // The attached MCP client uses the session API while the timeline is visible.
    session->loop(9., 13.);
    QTRY_COMPARE(pane->property("a").toDouble(), 9.);
    QTRY_COMPARE(pane->property("b").toDouble(), 13.);
    session->clearLoop();
    QTRY_COMPARE(pane->property("a").toDouble(), -1.);
    QTRY_COMPARE(pane->property("b").toDouble(), -1.);
    QTest::keyClick(window_, Qt::Key_Q);
    QCOMPARE(pane->property("a").toDouble(), 10.);
    session->seek(12., false);
    QTRY_COMPARE(pane->property("position").toDouble(), 12.);
    QTest::keyClick(window_, Qt::Key_E);
    QCOMPARE(pane->property("b").toDouble(), 12.);
    session->seek(11., false);
    QTRY_COMPARE(pane->property("position").toDouble(), 11.);
    session->setOption("pause", "no");
    QTRY_VERIFY(pane->property("position").toDouble() < 11.);
    QTest::keyClick(window_, Qt::Key_W);
    QTRY_VERIFY(pane->property("position").toDouble() > 12.);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    session->seek(12., false);
    QTRY_COMPARE(pane->property("position").toDouble(), 12.);
    QCOMPARE(pane->property("a").toDouble(), -1.);
    QCOMPARE(pane->property("b").toDouble(), -1.);
    QTest::keyClick(window_, Qt::Key_Period);
    QTest::qWait(180);
    QCOMPARE(pane->property("position").toDouble(), 12.);
    QTest::keyClick(window_, Qt::Key_Comma);
    QTest::qWait(180);
    QCOMPARE(pane->property("position").toDouble(), 12.);

    auto *dialog = window_->findChild<QObject *>("mcpSettingsDialog");
    QVERIFY(dialog);
    QVERIFY(QMetaObject::invokeMethod(dialog, "open", Q_ARG(QVariant, "keys")));
    QTRY_VERIFY(item("shortcut-markA"));
    auto *binding = item("shortcut-markA");
    QVERIFY(QMetaObject::invokeMethod(binding, "clicked"));
    QTest::keyClick(window_, Qt::Key_E);
    QVERIFY(binding->property("recording").toBool());
    QVERIFY(!dialog->property("dirty").toBool());
    QTest::keyClick(window_, Qt::Key_K);
    QCOMPARE(binding->property("text").toString(), QString("K"));
    QVERIFY(QMetaObject::invokeMethod(item("shortcut-simpleControls"), "clicked"));
    QTest::keyClick(window_, Qt::Key_J, Qt::ControlModifier);
    QVERIFY(QMetaObject::invokeMethod(item("saveGeneralSettings"), "clicked"));
    QTRY_COMPARE(QSettings{}.value("Keyboard/overrides").toMap().value("markA").toString(), QString("K"));
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QTest::keyClick(window_, Qt::Key_Q);
    QCOMPARE(pane->property("a").toDouble(), -1.);
    QTest::keyClick(window_, Qt::Key_K);
    QCOMPARE(pane->property("a").toDouble(), 12.);
    QTest::keyClick(window_, Qt::Key_I);
    QVERIFY(!pane->property("simple").toBool());
    QTest::keyClick(window_, Qt::Key_J, Qt::ControlModifier);
    QTRY_VERIFY(pane->property("simple").toBool());
    QTest::keyClick(window_, Qt::Key_J, Qt::ControlModifier);
    QTRY_VERIFY(!pane->property("simple").toBool());
    QVERIFY(QMetaObject::invokeMethod(dialog, "open", Q_ARG(QVariant, "keys")));
    QVERIFY(QMetaObject::invokeMethod(item("resetShortcutDefaults"), "clicked"));
    QVERIFY(QMetaObject::invokeMethod(item("saveGeneralSettings"), "clicked"));
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
    auto *settings = window_->findChild<QObject *>("videoPlaybackSettings");
    QVERIFY(settings && QMetaObject::invokeMethod(settings, "open"));
    QTRY_VERIFY(settings->property("opened").toBool());
    save("video-playback-settings");
    QVERIFY(QMetaObject::invokeMethod(settings, "close"));
  }
  void videoDropAppendsToPlaylist() {
    QTemporaryDir media(root_ + "/video-drop-XXXXXX");
    QVERIFY(media.isValid());
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    const auto other = media.filePath("other");
    QVERIFY(QDir().mkpath(other));
    const auto first = media.filePath("01.mp4");
    const auto second = media.filePath("02.mp4");
    const auto third = other + "/02.mp4";
    const auto fourth = other + "/01.mp4";
    const auto sibling = other + "/03.mp4";
    for (const auto &path : {first, second, third, fourth, sibling})
      QVERIFY(QFile::copy(clip, path));
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] {
      desktop_->clearAsset();
      window_->resize(original);
    });
    window_->resize(1280, 800);
    desktop_->openPath(first);
    auto *list = desktop_->videos();
    QTRY_COMPARE(list->rowCount(), 2);
    QTRY_VERIFY(item("videoPlaylist") && item("videoPlaylist")->isVisible());
    const auto revision = desktop_->sessionRevision();
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    const bool hasPlayer = QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll");
    const auto position = [&] { return session->status().value("time-pos", -1).toDouble(); };
    if (hasPlayer) {
      QTRY_VERIFY(session->status().value("duration").toDouble() > 10);
      session->setOption("pause", "yes");
      QTRY_VERIFY(session->status().value("pause").toBool());
      session->seek(10, false);
      QTRY_VERIFY(!session->seekPending() && std::abs(position() - 10.) < .02);
    }
    auto dropFiles = [&](QQuickItem *target, const QStringList &paths) {
      QMimeData mime;
      QList<QUrl> urls;
      for (const auto &path : paths) urls.append(QUrl::fromLocalFile(path));
      mime.setUrls(urls);
      const auto point = target->mapToScene(target->boundingRect().center());
      QDragEnterEvent enter(point, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
      QCoreApplication::sendEvent(window_, &enter);
      QDropEvent drop(point, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
      QCoreApplication::sendEvent(window_, &drop);
      return drop.isAccepted();
    };
    auto *panel = item("videoPlaylist");
    QVERIFY(dropFiles(panel, {third, second, other, fourth, third, small_ + "/唯一图片.png"}));
    QTRY_COMPARE(list->rowCount(), 4);
    QVERIFY(dropFiles(panel, {third}));
    QCOMPARE(list->rowCount(), 4);
    QCOMPARE(desktop_->sessionRevision(), revision);
    QCOMPARE(desktop_->asset().value("path").toString(), first);
    if (hasPlayer) {
      QVERIFY(session->status().value("pause").toBool());
      QVERIFY(std::abs(position() - 10.) < .02);
      session->setOption("pause", "no");
      QTRY_VERIFY(position() > 10.);
    }
    const auto late = media.filePath("later.mp4");
    QVERIFY(QFile::copy(clip, late));
    QVERIFY(dropFiles(panel, {late}));
    if (hasPlayer) {
      QVERIFY(!session->status().value("pause").toBool());
    }
    QCOMPARE(desktop_->sessionRevision(), revision);
    QStringList order;
    for (int i = 0; i < list->rowCount(); ++i)
      order << list->index(i, 0).data(FileList::Path).toString();
    QCOMPARE(order, QStringList({first, second, third, fourth, late}));
    for (const auto &path : {second, third, fourth}) {
      desktop_->adjacentVideo(1);
      QTRY_COMPARE(desktop_->asset().value("path").toString(), path);
      QTRY_VERIFY(!desktop_->busy());
      QCOMPARE(list->rowCount(), 5);
    }
    QVERIFY(dropFiles(item("videoViewport"), {sibling}));
    QTRY_COMPARE(desktop_->asset().value("path").toString(), sibling);
    QTRY_COMPARE(list->rowCount(), 3);
  }
  void choiceScrollDrag() {
    QQmlComponent component(engine_.get());
    component.loadFromModule("FormaView.TestUI", "Choice");
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    QStringList labels;
    for (int i = 0; i < 1000; ++i)
      labels << QString("Action %1").arg(i);
    std::unique_ptr<QObject> object(component.createWithInitialProperties(
        {{"objectName", "testChoice"}, {"labels", labels}, {"currentIndex", 0}}));
    auto *choice = qobject_cast<QQuickItem *>(object.get());
    QVERIFY(choice);
    choice->setParentItem(window_->contentItem());
    choice->setPosition({250, 140});
    choice->setZ(100);
    choice->setWidth(92);
    QSignalSpy activated(choice, SIGNAL(activated(int)));
    const auto open = [&] {
      QTest::mouseClick(window_, Qt::LeftButton, {},
                        choice->mapToScene(choice->boundingRect().center()).toPoint());
    };
    open();
    QTRY_VERIFY(item("testChoicePopupList"));
    waitForLayoutFrame();
    auto *list = item("testChoicePopupList");
    auto *bar = item("testChoiceScrollBar");
    QVERIFY(bar);
    auto *row = list->property("currentItem").value<QQuickItem *>();
    QVERIFY(row && row->width() >= 138);
    QVERIFY(row->mapRectToScene(row->boundingRect()).right() <= bar->mapToScene({0, 0}).x() + 1);
    const auto point = list->mapToScene(list->boundingRect().center());
    QTest::mouseMove(window_, point.toPoint());
    QWheelEvent wheel(point, window_->mapToGlobal(point.toPoint()), {}, QPoint(0, -120),
                      Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(window_, &wheel);
    QTRY_VERIFY(list->property("contentY").toReal() > 0);
    QTRY_VERIFY(!list->property("moving").toBool());
    const auto scrolled = list->property("contentY").toReal();
    QTest::mouseClick(window_, Qt::LeftButton, {}, bar->mapToScene(bar->boundingRect().center()).toPoint());
    QTRY_VERIFY(list->property("contentY").toReal() > scrolled);
    dragVerticalBar(bar, list);
    QVERIFY(item("testChoicePopupList"));
    QCOMPARE(activated.count(), 0);
    QCOMPARE(choice->property("currentIndex").toInt(), 0);
    QTest::mouseClick(window_, Qt::LeftButton, {}, list->mapToScene({24, list->height()-14}).toPoint());
    QTRY_COMPARE(choice->property("currentIndex").toInt(), 999);
    QCOMPARE(activated.count(), 1);
    QTRY_VERIFY(!item("testChoicePopupList"));
    choice->setProperty("currentIndex", 0);
    choice->setProperty("labels", labels.mid(0, 3));
    open();
    QTRY_VERIFY(item("testChoicePopupList"));
    QTRY_VERIFY(!item("testChoiceScrollBar"));
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!item("testChoicePopupList"));
  }

  void videoPlaylistScrollDrag() {
    QTemporaryDir dir(root_ + "/playlist-scroll-XXXXXX");
    QVERIFY(dir.isValid());
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    for (int i = 0; i < 128; ++i)
      QVERIFY(QFile::copy(clip, dir.filePath(QString("%1.mp4").arg(i, 3, 10, QChar('0')))));
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(original); });
    window_->resize(1280, 760);
    desktop_->openPath(dir.filePath("000.mp4"));
    QTRY_COMPARE(desktop_->videos()->rowCount(), 128);
    QTRY_VERIFY(item("videoPlaylistItems") && item("videoPlaylistEntry"));
    auto *list = item("videoPlaylistItems");
    auto *bar = item("videoPlaylistScrollBar");
    QVERIFY(bar);
    auto *row = item("videoPlaylistEntry");
    QVERIFY(row->mapRectToScene(row->boundingRect()).right() <= bar->mapToScene({0, 0}).x() + 1);
    const int selected = list->property("currentIndex").toInt();
    const auto playing = desktop_->asset().value("path");
    dragVerticalBar(bar, list);
    QCOMPARE(list->property("currentIndex").toInt(), selected);
    QCOMPARE(desktop_->asset().value("path"), playing);
    QVERIFY(!item("videoPlaylist")->property("explicitSelection").toBool());
    QVERIFY(window_->grabWindow().save(root_ + "/playlist-scroll.png"));
  }

  void videoMenuScrollDrag() {
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Requires the video runtime");
    QTest::failOnWarning(QRegularExpression(".*(ReferenceError|TypeError|Binding loop detected|Unable to assign).*"));
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(original); });
    window_->resize(1280, 600);
    desktop_->openPath(QFINDTESTDATA("fixtures/subtitle-choice.mkv"));
    QTRY_VERIFY(item("videoSession") && item("videoPlayerPane"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    auto *pane = item("videoPlayerPane");
    QVERIFY(session);
    QTRY_VERIFY_WITH_TIMEOUT(pane->property("subtitleIndex").toInt() > 0, 15000);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    const auto open = [&](const char *button) {
      pane->setProperty("controlsShown", true);
      QTRY_VERIFY(item(button) && item(button)->isEnabled());
      auto *control = item(button);
      waitForLayoutFrame();
      QTest::mouseClick(window_, Qt::LeftButton, {},
                        control->mapToScene(control->boundingRect().center()).toPoint());
    };
    const int selected = pane->property("subtitleIndex").toInt();
    open("videoSubtitleTrackButton");
    QTRY_VERIFY(item("videoSubtitleRowScrollBar") && item("videoSubtitleRowList"));
    auto *tracks = item("videoSubtitleRowList");
    QVERIFY(QMetaObject::invokeMethod(tracks, "positionViewAtBeginning"));
    dragVerticalBar(item("videoSubtitleRowScrollBar"), tracks);
    QCOMPARE(pane->property("subtitleIndex").toInt(), selected);
    QVERIFY(item("videoSubtitleRowList"));
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!item("videoSubtitleRowList"));
    open("videoMenuButton");
    QTRY_VERIFY(item("videoOptionsList") && item("videoMenuScrollBar"));
    auto *options = item("videoOptionsList");
    auto *bar = item("videoMenuScrollBar");
    dragVerticalBar(bar, options);
    QVERIFY(item("videoOptionsList"));
    QVERIFY(options->mapRectToScene(options->boundingRect()).right() <= bar->mapToScene({0, 0}).x() + 1);
    QVERIFY(session->status().value("pause").toBool());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!item("videoOptionsList"));
  }

  void videoPlaylistRemoveSelection() {
    QTemporaryDir dir(root_ + "/playlist-remove-XXXXXX");
    QVERIFY(dir.isValid());
    const auto first = dir.filePath("1.mp4"), second = dir.filePath("2.mp4"), third = dir.filePath("3.mp4");
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    for (const auto &file : {first, second, third}) QVERIFY(QFile::copy(clip, file));
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(original); });
    window_->resize(1280, 800);
    desktop_->openPath(first);
    auto *list = desktop_->videos();
    QTRY_COMPARE(list->rowCount(), 3);
    QTRY_VERIFY(item("videoPlaylistItems"));
    QTRY_VERIFY(visualItems(item("videoPlaylistItems"), "videoPlaylistEntry").size() == 3);
    const auto point = [&](const QString &path) {
      for (auto *entry : visualItems(item("videoPlaylistItems"), "videoPlaylistEntry"))
        if (entry->property("filePath") == path)
          return entry->mapToScene(entry->boundingRect().center()).toPoint();
      return QPoint(-1,-1);
    };
    const auto revision = desktop_->sessionRevision();
    QTest::mouseClick(window_, Qt::LeftButton, {}, point(second));
    QTest::mouseClick(window_, Qt::LeftButton, Qt::ControlModifier, point(third));
    QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier, point(second));
    auto *menu = window_->findChild<QObject *>("playlistContextMenu");
    QTRY_VERIFY(menu && menu->property("visible").toBool());
    QCOMPARE(menu->property("targetPath").toString(), second);
    QVERIFY(window_->findChild<QObject *>("playlistRevealFile"));
    clickVisibleMenuItem("playlistRemoveFile");
    QTRY_COMPARE(list->rowCount(), 1);
    QCOMPARE(desktop_->sessionRevision(), revision);
    QVERIFY(QFileInfo::exists(second) && QFileInfo::exists(third));
    QVERIFY(desktop_->appendVideoUrls({QUrl::fromLocalFile(third)}));
    desktop_->refresh();
    QTRY_VERIFY(!desktop_->busy());
    QCOMPARE(list->rowCount(), 2);
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, point(first));
    QTest::keyClick(window_, Qt::Key_Delete);
    QTRY_COMPARE(desktop_->asset().value("path").toString(), third);
    QCOMPARE(list->rowCount(), 1);
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, point(third));
    QTest::keyClick(window_, Qt::Key_Delete);
    QTRY_VERIFY(desktop_->asset().isEmpty());
    QCOMPARE(list->rowCount(), 0);
    for (const auto &file : {first, second, third}) QVERIFY(QFileInfo::exists(file));
  }
  void videoPlaylistTrashSelectedFile() {
    QTemporaryDir dir(root_ + "/playlist-trash-XXXXXX");
    QVERIFY(dir.isValid());
    const auto playing = dir.filePath("playing.mp4"), selected = dir.filePath("selected.mp4");
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    const auto indexed = qEnvironmentVariable("FORMAVIEW_TRASH_INDEXED_VIDEO");
    QVERIFY(QFile::copy(indexed.isEmpty() ? clip : indexed, playing));
    QVERIFY(QFile::copy(clip, selected));
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(original); });
    window_->resize(1280, 800);
    desktop_->openPath(playing);
    QTRY_COMPARE(desktop_->asset().value("path").toString(), playing);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    QTRY_VERIFY(session->status().value("duration").toDouble() > 0);
    if (!indexed.isEmpty()) QVERIFY(session->status().value("indexed-review").toBool());
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    QTRY_VERIFY(item("videoPlaylistItems"));
    QTRY_COMPARE(visualItems(item("videoPlaylistItems"), "videoPlaylistEntry").size(), 2);
    const auto entryFor = [&](const QString &path) -> QQuickItem * {
      for (auto *entry : visualItems(item("videoPlaylistItems"), "videoPlaylistEntry"))
        if (entry->property("filePath").toString() == path) return entry;
      return nullptr;
    };
    const auto click = [&](QQuickItem *target, Qt::MouseButton button = Qt::LeftButton) {
      QVERIFY(target && target->isEnabled());
      QTest::mouseClick(window_, button, {}, target->mapToScene(target->boundingRect().center()).toPoint());
    };
    click(entryFor(selected));
    QTRY_VERIFY(item("videoPlaylistItems")->hasActiveFocus());
    QTest::keyClick(window_, Qt::Key_F2);
    QVERIFY(!item("sourceFileApply"));
    QTest::keyClick(window_, Qt::Key_Delete, Qt::AltModifier);
    QTRY_VERIFY(item("sourceFileCancel"));
    auto *dialog = window_->findChild<QObject *>("sourceFileDialog");
    QVERIFY(dialog);
    QCOMPARE(dialog->property("sourcePath").toString(), selected);
    click(item("sourceFileCancel"));
    QTRY_VERIFY(!item("sourceFileApply"));
    QCOMPARE(desktop_->videos()->rowCount(), 2);
    QVERIFY(QFileInfo::exists(selected));

    click(session, Qt::RightButton);
    clickVisibleMenuItem("videoTrashFile");
    QTRY_VERIFY(item("sourceFileCancel"));
    QCOMPARE(dialog->property("sourcePath").toString(), playing);
    click(item("sourceFileCancel"));
    QTRY_VERIFY(!item("sourceFileApply"));
    QVERIFY(session->status().value("pause").toBool());

    click(entryFor(playing), Qt::RightButton);
    clickVisibleMenuItem("playlistTrashFile");
    QTRY_VERIFY(item("sourceFileApply"));
    QCOMPARE(dialog->property("sourcePath").toString(), playing);
    QTest::keyClick(window_, Qt::Key_Enter, Qt::KeypadModifier);
    QTRY_VERIFY(!QFileInfo::exists(playing));
    QVERIFY(QFileInfo::exists(selected));
    QTRY_VERIFY(desktop_->asset().value("path").toString() != playing);
    auto *list = desktop_->videos();
    for (int row = 0; row < list->rowCount(); ++row)
      QVERIFY(list->data(list->index(row, 0), FileList::Path).toString() != playing);
  }
  void videoAudioDelayInSettings() {
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(QFINDTESTDATA("fixtures/audio-choice.mkv"));
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    QTRY_VERIFY(!session->tracks().isEmpty());
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    auto *dialog = window_->findChild<QObject *>("videoPlaybackSettings");
    QVERIFY(dialog && QMetaObject::invokeMethod(dialog, "open"));
    QTRY_VERIFY(item("videoAudioDelay") && item("videoAudioDelay")->isEnabled());
    auto *field = item("videoAudioDelay");
    field->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Up);
    QTRY_COMPARE(session->status().value("audio-delay").toDouble(), .05);
    session->setOption("audio-delay", -.125);
    QTRY_COMPARE(field->property("value").toInt(), -125);
    QVERIFY(session->status().value("pause").toBool());
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
  }
  void videoAudioTracksAndSimpleControls() {
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Requires the video runtime");
    const auto sample = qEnvironmentVariable("FORMAVIEW_AUDIO_TEST_VIDEO");
    const auto path = sample.isEmpty() ? QFINDTESTDATA("fixtures/audio-choice.mkv") : sample;
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(original); });
    window_->resize(1280, 800);
    desktop_->openPath(path);
    QTRY_VERIFY(item("videoSession"));
    auto *s = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(s);
    auto *pane = item("videoPlayerPane");
    const auto selected = [&] { return pane->property("audioIndex").toInt(); };
    const auto playing = [&] { return !s->status().value("pause", true).toBool(); };
    const auto position = [&] { return s->status().value("time-pos").toDouble(); };
    const auto click = [&](const char *name) {
      auto *control = item(name);
      QVERIFY2(control && control->isEnabled(), name);
      QSignalSpy rendered(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QVERIFY(rendered.wait(3000));
      QVERIFY(control->height() > 0 && control->width() > 0);
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        control->mapToScene(control->boundingRect().center()).toPoint());
    };
    QTRY_COMPARE_WITH_TIMEOUT(selected(), 1, 15000);
    const auto tracks = s->tracks();
    const int trackCount = int(std::count_if(tracks.cbegin(), tracks.cend(),
      [](const QVariant &t) { return t.toMap().value("type") == "audio"; }));
    if (sample.isEmpty()) QCOMPARE(trackCount, 2);
    s->setOption("pause", "no");
    QTRY_VERIFY_WITH_TIMEOUT(playing() && position() > 0.15, 15000);
    const auto selectTrack = [&](int index, const char *trigger) {
      QMetaObject::invokeMethod(pane, "revealControls");
      click(trigger);
      const auto row = "videoAudioRow" + QByteArray::number(index);
      QTRY_VERIFY(item(row.constData()));
      click(row.constData());
      QTRY_COMPARE(selected(), index);
      QVERIFY(playing());
      const double before = position();
      QTRY_VERIFY_WITH_TIMEOUT(position() > before + 0.25, 5000);
      if (index) QTRY_VERIFY_WITH_TIMEOUT(!s->status().value("audio-out-params").toMap().isEmpty(), 5000);
    };
    selectTrack(trackCount > 1 ? 2 : 0, "videoAudioTrackButton");
    QMetaObject::invokeMethod(pane, "revealControls");
    click("videoMenuButton");
    QTRY_VERIFY(item("videoSimpleModeAction"));
    click("videoSimpleModeAction");
    QTRY_VERIFY(pane->property("simple").toBool());
    QCOMPARE(pane->property("mode").toString(), "normal");
    QCOMPARE(window_->size(), QSize(1280, 800));
    auto *bar = item("videoGlassControls");
    QVERIFY(bar && bar->height() <= 48);
    const auto videoRect = [&] { return s->mapRectToScene(s->boundingRect()); };
    QVERIFY(videoRect().bottom() <= bar->mapToScene(QPointF()).y() + 0.01);
    selectTrack(1, "videoSimpleAudioButton");
    s->setOption("pause", "yes");
    QTRY_VERIFY(!playing());
    QTRY_VERIFY_WITH_TIMEOUT(!bar->isVisible(), 3000);
    const auto pausedRect = videoRect();
    item("videoViewport")->forceActiveFocus();
    for (const auto key : {Qt::Key_F, Qt::Key_D, Qt::Key_Right, Qt::Key_Q, Qt::Key_W}) {
      QTest::keyClick(window_, key);
      QCoreApplication::processEvents();
      QVERIFY(!bar->isVisible());
    }
    QCOMPARE(videoRect(), pausedRect);
    QMetaObject::invokeMethod(pane, "revealControls");
    click("videoSimpleMenuButton");
    QTRY_VERIFY(item("videoSimpleModeAction"));
    click("videoSimpleModeAction");
    QTRY_VERIFY(!pane->property("simple").toBool());
    QTRY_VERIFY(videoRect().height() < pausedRect.height());
    pane->setProperty("controlsShown", false);
    QTest::keyClick(window_, Qt::Key_F);
    QVERIFY(!bar->isVisible());
  }
  void videoLayoutToggleWithCaptions() {
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Requires the video runtime");
    QTemporaryDir shots(root_ + "/layout-shots-XXXXXX");
    QVERIFY(shots.isValid());
    QSettings{}.setValue("Video/directory", QUrl::fromLocalFile(shots.path()));
    const auto sample = qEnvironmentVariable("FORMAVIEW_SUBTITLE_TEST_VIDEO");
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] {
      desktop_->clearAsset();
      window_->resize(original);
      QSettings{}.remove("Video/directory");
    });
    window_->resize(1280, 800);
    desktop_->openPath(sample.isEmpty() ? QFINDTESTDATA("fixtures/subtitle-choice.mkv") : sample);
    QTRY_VERIFY(item("videoSession"));
    auto *s = qobject_cast<VideoSession *>(item("videoSession"));
    auto *pane = item("videoPlayerPane");
    s->setOption("pause", "yes");
    QTRY_VERIFY_WITH_TIMEOUT(s->status().value("pause").toBool() && s->status().value("duration").toDouble() > 10, 15000);
    s->seek(10, false);
    QTRY_VERIFY_WITH_TIMEOUT(!s->seekPending() && !s->status().value("sub-text").toString().isEmpty(), 15000);
    const auto reveal = [&] { QMetaObject::invokeMethod(pane, "revealControls"); };
    const auto click = [&](const char *name, double fraction = .5) {
      reveal();
      QSignalSpy rendered(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QVERIFY(rendered.wait(3000));
      auto *control = item(name);
      QVERIFY2(control && control->isEnabled(), name);
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        control->mapToScene(QPointF(control->width()*fraction, control->height()/2)).toPoint());
    };
    const auto captionPixels = [&] {
      const auto pixels = window_->grabWindow();
      const auto video = s->mapRectToScene(s->boundingRect());
      const auto scale = pixels.width() / double(window_->width());
      return pixels.copy(QRectF(video.x()*scale, (video.y()+video.height()*.65)*scale,
                                video.width()*scale, video.height()*.35*scale).toRect());
    };
    for (const bool full : {false, true}) {
      if (full) click("videoFullscreenButton");
      QTRY_COMPARE(window_->visibility() == QWindow::FullScreen, full);
      for (const bool simple : {true, false}) {
        click("videoLayoutToggle");
        QTRY_COMPARE(pane->property("simple").toBool(), simple);
        reveal();
        QTest::qWait(200);
        auto *bar = item("videoGlassControls");
        QVERIFY(bar);
        QVERIFY(s->mapRectToScene(s->boundingRect()).bottom() <= bar->mapToScene(QPointF()).y() + .01);
        QVERIFY(!s->status().value("sub-text").toString().isEmpty());
        const auto withText = captionPixels();
        QVERIFY(!withText.isNull());
        s->toggleSubtitles();
        QTRY_COMPARE(s->status().value("sub-visibility").toBool(), false);
        QTRY_VERIFY(captionPixels() != withText);
        s->toggleSubtitles();
        QTRY_VERIFY(s->status().value("sub-visibility").toBool());
        QTRY_COMPARE(captionPixels(), withText);
        reveal();
        const auto name = QString("controls-%1-%2.png").arg(full ? "full" : "window", simple ? "simple" : "standard");
        QVERIFY(window_->grabWindow().save(root_ + "/" + name));
        if (simple) {
          click("videoVolume", full ? .7 : .3);
          QTRY_VERIFY(qAbs(s->status().value("volume").toDouble() - (full ? 70 : 30)) < 10);
          QSignalSpy saved(s, &VideoSession::screenshotSaved);
          click("videoShotButton");
          QTRY_COMPARE_WITH_TIMEOUT(saved.count(), 1, 10000);
          const auto path = saved.first().first().toString();
          QCOMPARE(QFileInfo(path).absolutePath(), shots.path());
          // A 16-bit UHD capture needs more than the test suite's 32 MiB limit.
          const int previousLimit = QImageReader::allocationLimit();
          const auto restoreLimit = qScopeGuard([&] { QImageReader::setAllocationLimit(previousLimit); });
          QImageReader::setAllocationLimit(128);
          QVERIFY(!QImage(path).isNull());
          pane->setProperty("notice", "");
        }
      }
      QTest::keyClick(window_, Qt::Key_I);
      QTRY_VERIFY(pane->property("simple").toBool());
      QTest::keyClick(window_, Qt::Key_I);
      QTRY_VERIFY(!pane->property("simple").toBool());
    }
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_COMPARE(pane->property("mode").toString(), QString("normal"));
    QCOMPARE(window_->size(), QSize(1280, 800));
  }
  void videoEmbeddedSubtitleSelection() {
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Requires the video runtime");
    const auto sample = qEnvironmentVariable("FORMAVIEW_SUBTITLE_TEST_VIDEO");
    const auto path = sample.isEmpty() ? QFINDTESTDATA("fixtures/subtitle-choice.mkv") : sample;
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(original); });
    window_->resize(1280, 800);
    desktop_->setLanguage("zh-CN");
    desktop_->openPath(path);
    QTRY_VERIFY(item("videoSession"));
    auto *s = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(s);
    const auto selected = [&]() -> QVariantMap {
      for (const auto &value : s->status().value("track-list").toList()) {
        const auto t = value.toMap();
        if (t.value("type") == "sub" && t.value("selected").toBool()) return t;
      }
      return {};
    };
    QTRY_VERIFY_WITH_TIMEOUT(selected().value("title").toString().contains("简"), 15000);
    s->setOption("pause", "yes");
    QTRY_VERIFY(s->status().value("pause").toBool());
    s->seek(10, false);
    QTRY_VERIFY_WITH_TIMEOUT(!s->seekPending() && !s->status().value("sub-text").toString().isEmpty(), 15000);
    item("videoPlayerPane")->setProperty("controlsShown", false);
    const auto frame = [&]() {
      const auto whole = window_->grabWindow();
      auto *view = item("videoViewport");
      const auto area = view->mapRectToScene(view->boundingRect());
      const auto scale = whole.width() / double(window_->width());
      return whole.copy(QRectF(area.x()*scale, (area.y()+area.height()*.5)*scale,
                               area.width()*scale, area.height()*.5*scale).toRect());
    };
    QTest::qWait(250);
    const auto withText = frame();
    QVERIFY(!withText.isNull());
    s->toggleSubtitles();
    QTRY_COMPARE(s->status().value("sub-visibility").toBool(), false);
    QTest::qWait(250);
    const auto withoutText = frame();
    QVERIFY2(withText != withoutText, "Hiding subtitles must change the paused video pixels");
    s->toggleSubtitles();
    QTRY_VERIFY(s->status().value("sub-visibility").toBool());
    QTRY_COMPARE(frame(), withText);
    s->setOption("sid", "no");
    QTRY_VERIFY(selected().isEmpty());
    s->toggleSubtitles();
    QTRY_VERIFY(selected().value("title").toString().contains("简"));

    const auto click = [&](QQuickItem *control) {
      QSignalSpy rendered(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QVERIFY(rendered.wait(3000));
      QVERIFY(control->height() > 0 && control->width() > 0);
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        control->mapToScene(control->boundingRect().center()).toPoint());
    };
    auto *pane = item("videoPlayerPane");
    pane->setProperty("controlsShown", true);
    QTRY_VERIFY(item("videoSubtitleTrackButton"));
    window_->requestActivate();
    QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
    click(item("videoSubtitleTrackButton"));
    QTRY_VERIFY(item("videoSubtitleRowList"));
    auto *openList = item("videoSubtitleRowList");
    if (openList->property("count").toInt() >= 9 || sample.isEmpty()) {
      QTRY_VERIFY(item("videoSubtitleRowSearch"));
      auto *search = item("videoSubtitleRowSearch");
      QTRY_VERIFY(search->hasActiveFocus());
      click(search);
      QTRY_VERIFY(search->hasActiveFocus());
      const auto searchOrigin = search->mapToScene(QPointF());
      const auto fullListHeight = openList->height();
      QTest::keyClick(window_, Qt::Key_Z);
      QTest::keyClick(window_, Qt::Key_Z);
      QTest::keyClick(window_, Qt::Key_Z);
      QTRY_COMPARE(openList->property("count").toInt(), 0);
      QTRY_VERIFY(item("videoSubtitleRowNoMatches"));
      const auto before = selected()["id"];
      QTest::keyClick(window_, Qt::Key_Return);
      QCOMPARE(selected()["id"], before);
      QVERIFY(search->hasActiveFocus());
      QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
      QInputMethodEvent commit;
      commit.setCommitString("繁體");
      QCoreApplication::sendEvent(QGuiApplication::focusObject(), &commit);
      QTRY_COMPARE(search->property("text").toString(), QString("繁體"));
      QTRY_COMPARE(openList->property("count").toInt(), 1);
      QVERIFY(!item("videoSubtitleRowNoMatches"));
      QTRY_VERIFY(openList->height() < fullListHeight / 2);
      const auto currentOrigin = [&] { return search->mapToScene(QPointF()); };
      QTRY_VERIFY2(QLineF(searchOrigin, currentOrigin()).length() < 2,
                   qPrintable(QString("Search moved from (%1, %2) to (%3, %4)")
                     .arg(searchOrigin.x()).arg(searchOrigin.y()).arg(currentOrigin().x()).arg(currentOrigin().y())));
      save("subtitle-track-search");
      QTest::keyClick(window_, Qt::Key_Down);
      QTRY_VERIFY(!search->hasActiveFocus());
      QTest::keyClick(window_, Qt::Key_Return);
      QTRY_VERIFY(selected()["title"].toString().contains("繁體"));
      QTRY_VERIFY(!item("videoSubtitleRowSearch"));
      QVERIFY(s->status().value("pause").toBool());
      pane->setProperty("controlsShown", true);
      click(item("videoSubtitleTrackButton"));
      QTRY_VERIFY(item("videoSubtitleRowSearch"));
      QCOMPARE(item("videoSubtitleRowSearch")->property("text").toString(), QString());
      QTRY_VERIFY(item("videoSubtitleRowSearch")->hasActiveFocus());
      const auto activeIndex = pane->property("subtitleIndex").toInt();
      QVERIFY(activeIndex > 0);
      QTest::keyClick(window_, Qt::Key_Space);
      QTest::keyClick(window_, Qt::Key_Return);
      QTRY_VERIFY(!item("videoSubtitleRowSearch"));
      pane->setProperty("controlsShown", true);
      click(item("videoSubtitleTrackButton"));
      QTRY_VERIFY(item("videoSubtitleRowSearch"));
      QCOMPARE(pane->property("subtitleIndex").toInt(), activeIndex);
      QVERIFY(s->status().value("pause").toBool());
    }
    // On a long list the active Chinese track is near the bottom. Scroll to
    // the first language through the menu before clicking its actual row.
    auto *list = item("videoSubtitleRowList");
    QVERIFY(list);
    QVERIFY(QMetaObject::invokeMethod(list, "positionViewAtBeginning"));
    QTRY_VERIFY(item("videoSubtitleRow1"));
    auto *row = item("videoSubtitleRow1");
    QTRY_VERIFY(row->mapToScene(row->boundingRect().center()).y() >
                list->mapToScene(QPointF()).y());
    click(row);
    QTRY_VERIFY(selected().value("lang").toString().startsWith("en"));
    QVERIFY(s->status().value("pause").toBool());
    QCOMPARE(pane->property("subtitleIndex").toInt(), 1);
    pane->setProperty("controlsShown", true);
    click(item("videoSubtitleTrackButton"));
    QTRY_VERIFY(item("videoSubtitleRow0"));
    click(item("videoSubtitleRow0"));
    QTRY_COMPARE(pane->property("subtitleIndex").toInt(), 0);
    s->toggleSubtitles();
    QTRY_COMPARE(pane->property("subtitleIndex").toInt(), 1);
    QVERIFY(selected().value("lang").toString().startsWith("en"));
  }
  void videoPlaylistViews() {
    QTemporaryDir media(root_ + "/video-list-XXXXXX");
    QVERIFY(media.isValid());
    const auto clip = QFINDTESTDATA("fixtures/seek-clock.mp4");
    QStringList paths;
    for (int i = 1; i <= 18; ++i) {
      paths << media.filePath(QStringLiteral("片段 %1.mp4").arg(i, 2, 10, QChar('0')));
      QVERIFY(QFile::copy(clip, paths.last()));
    }
    const auto original = window_->size();
    const auto restore = qScopeGuard([&] {
      desktop_->clearAsset();
      window_->resize(original);
    });
    window_->resize(1500, 800);
    desktop_->openPath(paths.first());
    QTRY_COMPARE(desktop_->videos()->rowCount(), paths.size());
    const auto click = [&](QQuickItem *control) {
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        control->mapToScene(control->boundingRect().center()).toPoint());
    };
    QTRY_VERIFY(item("videoPlaylistViewToggle") && item("videoPlaylistEntry"));
    auto *toggle = item("videoPlaylistViewToggle");
    auto *entry = item("videoPlaylistEntry");
    QVERIFY(toggle && entry);
    const auto compactHeight = entry->height();
    QVERIFY(compactHeight < 40);
    QTRY_VERIFY(!item("videoPlaylistScrollBar"));
    click(toggle);
    QTRY_VERIFY(item("videoPlaylistThumbnail"));
#ifdef FORMAVIEW_VIDEO_THUMBNAILS
    QTRY_COMPARE_WITH_TIMEOUT(item("videoPlaylistThumbnail")->property("status").toInt(), 1, 10000);
#endif
    QCOMPARE(desktop_->asset().value("path").toString(), paths.first());
    QTRY_VERIFY(item("videoPlaylistScrollBar"));
    auto *playlist = item("videoPlaylistItems");
    dragVerticalBar(item("videoPlaylistScrollBar"), playlist);
    QCOMPARE(desktop_->asset().value("path").toString(), paths.first());
    QVERIFY(QMetaObject::invokeMethod(playlist, "positionViewAtBeginning"));
    const auto entries = visualItems(item("videoPlaylistItems"), "videoPlaylistEntry");
    auto second = std::find_if(entries.cbegin(), entries.cend(), [&](auto *row) {
      return row->property("filePath").toString() == paths[1];
    });
    QVERIFY(second != entries.cend());
    click(*second);
    QCOMPARE(desktop_->asset().value("path").toString(), paths.first());
    QTest::keyClick(window_, Qt::Key_Return);
    QTRY_COMPARE(desktop_->asset().value("path").toString(), paths[1]);
    if (QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll")) {
      QTRY_VERIFY(item("videoPlayerPane")->property("position").toDouble() > 0.);
    }
    save("video-playlist-thumbnails");
    click(toggle);
    QTRY_VERIFY(item("videoPlaylistEntry") && item("videoPlaylistEntry")->height() == compactHeight);
    QCOMPARE(desktop_->asset().value("path").toString(), paths[1]);
  }
  void videoLongFlvSeekAndStep() {
    const auto path = qEnvironmentVariable("FORMAVIEW_LONG_FLV_FIXTURE");
    if (path.isEmpty()) QSKIP("Requires a long local AVC FLV recording at 60 fps");
    QVERIFY(QFileInfo::exists(path));
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(path);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    const auto position = [&] { return session->status().value("time-pos", -1).toDouble(); };
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("duration").toDouble() > 600, 15000);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    const auto duration = session->status().value("duration").toDouble();
    for (double fraction : {.90, .20, .96}) {
      const double target = std::floor(duration * fraction);
      session->seek(target, false);
      QTRY_VERIFY_WITH_TIMEOUT(!session->seekPending() && std::abs(position() - target) < .02, 5000);
    }
    const auto paused = position();
    auto *viewport = item("videoViewport");
    QVERIFY(viewport);
    viewport->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_F);
    QTRY_VERIFY(std::abs(position() - paused - 1. / 60) < .003);
    QTest::keyClick(window_, Qt::Key_D);
    QTRY_VERIFY(std::abs(position() - paused) < .003);
    QVERIFY(session->status().value("pause").toBool());
    session->togglePause();
    QTRY_VERIFY(!session->status().value("pause").toBool() && position() > paused + .05);
    const auto playingTarget = std::floor(duration / 10);
    session->seek(playingTarget, false);
    QTRY_VERIFY_WITH_TIMEOUT(!session->seekPending() && position() >= playingTarget - .02 &&
                             position() < playingTarget + 3., 5000);
    QVERIFY(!session->status().value("pause").toBool());
    QVERIFY(session->error().isEmpty());
  }
  void videoSdrDisplayReference_data() {
    QTest::addColumn<QString>("clip");
    QTest::addColumn<QString>("referenceFile");
    QTest::addColumn<QRect>("interior");
    const QRect pictureInterior(4, 6, 72, 30);
    QTest::newRow("untagged-gray-steps") << QFINDTESTDATA("fixtures/sdr-gray-steps.mp4") << QString() << pictureInterior;
    // The SDR target must still tone-map PQ. Its 10-bit Y' bars 122/180/239
    // produced levels 2/9/25 under the previous sRGB target; auto gives 8/18/31.
    QTest::newRow("hdr-pq-to-sdr") << QFINDTESTDATA("fixtures/hdr-pq-gray-steps.mkv")
                                  << QFINDTESTDATA("fixtures/hdr-srgb-reference.png") << QRect(6, 6, 13, 30);
    const auto clip = qEnvironmentVariable("FORMAVIEW_SDR_REFERENCE_VIDEO");
    const auto png = qEnvironmentVariable("FORMAVIEW_SDR_REFERENCE_PNG");
    if (!clip.isEmpty() || !png.isEmpty()) {
      QVERIFY2(!clip.isEmpty() && !png.isEmpty(), "Supply both the reference video and its independently decoded first frame");
      QTest::newRow("reference-first-frame") << clip << png << pictureInterior;
    }
  }
  void videoSdrDisplayReference() {
    QFETCH(QString, clip);
    QFETCH(QString, referenceFile);
    QFETCH(QRect, interior);
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Requires the video runtime");
    QImage reference;
    if (referenceFile.isEmpty()) {
      // The untagged H.264 fixture stores five neutral YUV bars at
      // Y' = 32, 64, 96, 128, 160 and Cb = Cr = 128 (8-bit limited range).
      reference = QImage(80, 45, QImage::Format_RGB32);
      for (int x = 0; x < reference.width(); ++x) {
        const int yCode = 32 + 32 * (x / 16);
        const int rgb = qRound((yCode - 16) * 255. / 219.);
        for (int y = 0; y < reference.height(); ++y)
          reference.setPixel(x, y, qRgb(rgb, rgb, rgb));
      }
    } else {
      QVERIFY2(reference.load(referenceFile), qPrintable(referenceFile));
    }
    QVERIFY2(QFileInfo::exists(clip), qPrintable(clip));
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(clip);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QTRY_VERIFY_WITH_TIMEOUT(session->status().value("duration").toDouble() > 0, 10000);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    session->seek(0, false);
    QTRY_VERIFY_WITH_TIMEOUT(!session->seekPending() && session->status().value("time-pos", -1).toDouble() == 0., 10000);
    const auto expected = reference.scaled(80, 45, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QImage sampled;
    const auto compareDisplay = [&] {
      const auto frame = window_->grabWindow();
      const auto area = session->mapRectToScene(session->boundingRect());
      const auto size = QSizeF(reference.size()).scaled(area.size(), Qt::KeepAspectRatio);
      QRectF picture(QPointF(), size);
      picture.moveCenter(area.center());
      if (frame.isNull() || picture.isEmpty()) return 255.;
      const auto dpr = double(frame.width()) / window_->width();
      sampled = frame.copy(QRectF(picture.topLeft() * dpr, size * dpr).toRect())
                    .scaled(expected.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
      if (sampled.isNull()) return 255.;
      // Compare block means across the interior, clear of player chrome.
      double error = 0;
      for (int y = interior.top(); y <= interior.bottom(); ++y) {
        for (int x = interior.left(); x <= interior.right(); ++x) {
          const auto a = sampled.pixelColor(x, y), b = expected.pixelColor(x, y);
          error += qAbs(a.red() - b.red()) + qAbs(a.green() - b.green()) + qAbs(a.blue() - b.blue());
        }
      }
      return error / (3 * interior.width() * interior.height());
    };
    double error = 255.;
    const bool matched = QTest::qWaitFor([&] { error = compareDisplay(); return error < 2.; }, 5000);
    if (!sampled.isNull())
      QVERIFY(sampled.save(root_ + "/sdr-" + QString::fromLatin1(QTest::currentDataTag()) + ".png"));
    qInfo() << "Rendered first frame vs independent SDR reference, mean absolute RGB error:" << error;
    QVERIFY2(matched, qPrintable(QString("Mean absolute RGB error %1 exceeds tolerance on the 0-255 scale").arg(error)));
  }
  void videoReviewDisplayLevels_data() {
    QTest::addColumn<bool>("full");
    QTest::addColumn<bool>("pauseDuringPlayback");
    QTest::newRow("window") << false << false;
    QTest::newRow("fullscreen") << true << false;
    QTest::newRow("window-after-play") << false << true;
    QTest::newRow("fullscreen-after-play") << true << true;
  }
  void videoReviewDisplayLevels() {
    QFETCH(bool, full);
    QFETCH(bool, pauseDuringPlayback);
    const auto clip = qEnvironmentVariable("FORMAVIEW_REVIEW_COLOR_VIDEO");
    if (clip.isEmpty()) QSKIP("Requires the indexed SDR HEVC review fixture");
    const auto originalSize = window_->size();
    const auto restore = qScopeGuard([&] {
      if (window_->visibility() == QWindow::FullScreen)
        QTest::keyClick(window_, Qt::Key_Escape);
      desktop_->clearAsset();
      window_->resize(originalSize);
    });
    window_->resize(1100, 730);
    desktop_->openPath(clip);
    QTRY_VERIFY(item("videoSession"));
    auto *s = qobject_cast<VideoSession *>(item("videoSession"));
    auto *pane = item("videoPlayerPane");
    if (full) {
      QVERIFY(QMetaObject::invokeMethod(pane, "changeMode", Q_ARG(QVariant, "full")));
      QTRY_COMPARE(window_->visibility(), QWindow::FullScreen);
    }
    QTRY_VERIFY_WITH_TIMEOUT(s->status().value("duration").toDouble() > 342, 15000);
    s->setOption("pause", "yes");
    QTRY_VERIFY(s->status().value("pause").toBool());
    s->seek(341.2, false);
    QTRY_VERIFY_WITH_TIMEOUT(!s->seekPending() && qAbs(s->status().value("time-pos").toDouble()-341.2)<.02, 10000);
    QTest::qWait(3000);
    item("videoViewport")->forceActiveFocus();
    if (pauseDuringPlayback) {
      s->setOption("speed", 1.);
      QTest::keyClick(window_, Qt::Key_Space);
      QTRY_VERIFY(!s->status().value("pause").toBool() && s->status().value("time-pos").toDouble() >= 341.40);
      QTest::keyClick(window_, Qt::Key_Space);
      QTRY_VERIFY(s->status().value("pause").toBool());
    }
    const auto first = pauseDuringPlayback ? Qt::Key_D : Qt::Key_F;
    const auto reverse = pauseDuringPlayback ? Qt::Key_F : Qt::Key_D;
    for (const auto key : {first, first, first, first, reverse, reverse})
      QTest::keyClick(window_, key);
    QVERIFY2(s->status().contains("visible-time"), "Must exercise cached display rather than native seek");
    const auto pts = s->status().value("visible-time").toDouble();
    const auto sample = [&] {
      const auto image = window_->grabWindow();
      const auto area = s->mapRectToScene(s->boundingRect());
      const auto dpr = image.width() / double(window_->width());
      // Stay inside the picture and clear of subtitles, letterboxing and controls.
      const QRectF crop(area.x()+.2*area.width(), area.y()+.35*area.height(),
                        .6*area.width(), .3*area.height());
      return image.copy(QRectF(crop.topLeft()*dpr, crop.size()*dpr).toRect())
          .scaled(96, 48, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    };
    QTest::qWait(300);
    const auto review = sample();
    s->seek(pts, false);
    QTRY_VERIFY_WITH_TIMEOUT(!s->seekPending() && qAbs(s->status().value("time-pos").toDouble()-pts)<.001, 10000);
    QTest::qWait(300);
    const auto native = sample();
    const auto tag = QString::fromLatin1(QTest::currentDataTag());
    QVERIFY(review.save(root_ + "/" + tag + "-review.png"));
    QVERIFY(native.save(root_ + "/" + tag + "-native.png"));
    QVERIFY(!review.isNull() && !native.isNull());
    // Render the same PTS during playback too. Slow playback keeps this frame
    // on screen long enough to read the window while the clock is running.
    s->setOption("mute", "yes");
    s->setOption("speed", .05);
    s->seek(pts - .1, false);
    QTRY_VERIFY_WITH_TIMEOUT(!s->seekPending() && qAbs(s->status().value("time-pos").toDouble()-(pts-.1))<.001, 10000);
    s->togglePause();
    QTRY_VERIFY_WITH_TIMEOUT(!s->status().value("pause").toBool() &&
        qAbs(s->status().value("time-pos").toDouble()-pts)<.001, 10000);
    const auto playing = sample();
    QVERIFY(!playing.isNull());
    QVERIFY(playing.save(root_ + "/" + tag + "-playing.png"));
    double playError = 0;
    double error = 0, bias = 0;
    for (int y=0; y<native.height(); ++y) {
      for (int x=0; x<native.width(); ++x) {
        const auto a = review.pixelColor(x,y), b = native.pixelColor(x,y);
        const auto c = playing.pixelColor(x,y);
        playError += std::abs(c.red()-b.red()) + std::abs(c.green()-b.green()) + std::abs(c.blue()-b.blue());
        for (auto delta : {a.red()-b.red(), a.green()-b.green(), a.blue()-b.blue()}) {
          error += std::abs(delta);
          bias += delta;
        }
      }
    }
    const double channels = 3*native.width()*native.height();
    qInfo() << "Same PTS" << pts << "review - native RGB bias" << bias/channels
            << "mean absolute difference" << error/channels << "playing vs paused" << playError/channels;
    QVERIFY2(playError/channels < 2.0, "Playing and paused native output must agree at the same PTS");
    QVERIFY2(error/channels < 2.0, "Cached review must agree with playback output at the same PTS");
  }
  void videoChapterNavigation() {
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/libmpv-2.dll"))
      QSKIP("Requires the video runtime");
    auto *prefs = engine_->singletonInstance<QObject *>("FormaView.TestUI", "VideoPreferences");
    const auto savedLayout = prefs->property("simpleControls");
    const auto restore = qScopeGuard([&] {
      prefs->setProperty("simpleControls", savedLayout);
      desktop_->clearAsset();
    });
    desktop_->openPath(QFINDTESTDATA("fixtures/chapter-navigation.mkv"));
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QTRY_COMPARE_WITH_TIMEOUT(session->chapters().size(), 3, 10000);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    QCOMPARE(session->chapterAt(.99), -1);
    QCOMPARE(session->chapterAt(1.), 0);
    QCOMPARE(session->chapterAt(3.), 1);
    QCOMPARE(session->chapterAt(7.9), 2);
    const auto position = [&] { return session->status().value("time-pos", -1).toDouble(); };
    session->seek(0, false);
    QTRY_VERIFY(!session->seekPending() && position() == 0);
    auto *pane = item("videoPlayerPane");
    item("videoViewport")->forceActiveFocus();
    pane->setProperty("controlsShown", false);
    for (const auto &[key, seconds] : {std::pair{Qt::Key_PageDown, 1.}, {Qt::Key_PageDown, 3.},
                                       {Qt::Key_PageUp, 1.}, {Qt::Key_PageUp, 1.}}) {
      QTest::keyClick(window_, key);
      QTRY_VERIFY(!session->seekPending() && position() == seconds);
      QVERIFY(session->status().value("pause").toBool());
      QVERIFY(!pane->property("controlsShown").toBool());
    }
    QTest::keyClick(window_, Qt::Key_PageDown);
    QTest::keyClick(window_, Qt::Key_PageDown);
    QTRY_VERIFY(!session->seekPending() && position() == 5.);
    QTest::keyClick(window_, Qt::Key_PageDown);
    QVERIFY(!session->seekPending());
    const auto moveOver = [&](double fraction) {
      QVERIFY(QMetaObject::invokeMethod(pane, "revealControls"));
      QSignalSpy rendered(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QVERIFY(rendered.wait(3000));
      QTRY_VERIFY(item("videoSeekTrack"));
      auto *track = item("videoSeekTrack");
      QTest::mouseMove(window_, track->mapToScene({track->width() * fraction, track->height()/2}).toPoint());
    };
    const auto tooltipText = [&] {
      auto *label = item("videoTimelineTooltipText");
      return label ? label->property("text").toString() : QString{};
    };
    for (int layout = 0; layout < 2; ++layout) {
      moveOver(.5);
      QTRY_VERIFY(item("videoChapterMarker"));
      QTRY_VERIFY(tooltipText().contains("<b>第二章</b>"));
      moveOver(.25);
      QTRY_VERIFY2_WITH_TIMEOUT(tooltipText().contains("Opening"),
                                qPrintable(QString("layout %1: %2").arg(layout).arg(tooltipText())), 900);
      moveOver(.8);
      const auto thirdTitle = session->chapters().at(2).toMap().value("title").toString().trimmed();
      QTRY_VERIFY(tooltipText().section("·", 1).contains(thirdTitle.isEmpty() ? QStringLiteral("3") : thirdTitle));
      moveOver(.05);
      QTRY_VERIFY(!tooltipText().isEmpty() && !tooltipText().contains("·"));
      auto *track = item("videoSeekTrack");
      const auto point = [&](double fraction) {
        return track->mapToScene({track->width() * fraction, track->height()/2}).toPoint();
      };
      QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, point(.05));
      QTest::mouseMove(window_, point(.5), 30);
      const bool updated = QTest::qWaitFor([&] { return tooltipText().contains("<b>第二章</b>"); }, 1000);
      QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, point(.5));
      QVERIFY2(updated, "Scrub feedback should follow the handle across chapter boundaries");
      QTRY_VERIFY(!session->seekPending() && std::abs(position() - 4.) <= .15);
      QVERIFY(QMetaObject::invokeMethod(pane, "toggleControlsLayout"));
    }
    desktop_->openPath(QFINDTESTDATA("fixtures/seek-clock.mp4"));
    QTRY_VERIFY(item("videoSession") && item("videoPlayerPane"));
    session = qobject_cast<VideoSession *>(item("videoSession"));
    pane = item("videoPlayerPane");
    QTRY_COMPARE(session->status().value("duration").toDouble(), 60.);
    moveOver(.5);
    QTRY_VERIFY(!tooltipText().isEmpty());
    QVERIFY(!tooltipText().contains("·"));
    QVERIFY(!item("videoChapterMarker"));
    QCOMPARE(session->chapterAt(30.), -1);
  }

  void videoReviewAcrossChapterAndSubtitles() {
    const auto clip = qEnvironmentVariable("FORMAVIEW_CHAPTER_REVIEW_FIXTURE");
    if (clip.isEmpty())
      QSKIP("Requires the indexed 4K60 clip with a second chapter at 20 seconds");
    QVERIFY(QFileInfo::exists(clip));
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(clip);
    QTRY_VERIFY(item("videoSession"));
    auto *session = qobject_cast<VideoSession *>(item("videoSession"));
    QVERIFY(session);
    QTRY_COMPARE_WITH_TIMEOUT(session->status().value("chapter-list").toList().size(), 2, 15000);
    session->setOption("pause", "yes");
    QTRY_VERIFY(session->status().value("pause").toBool());
    const auto position = [&] { return session->status().value("time-pos", -1).toDouble(); };
    const auto cached = [&] { return session->status().contains("visible-time"); };
    session->seek(12.5, false);
    session->step(false);
    QTRY_VERIFY(std::abs(session->status().value("visible-time", position()).toDouble()
                         - (12.5 - 1.0 / 60)) < .01);
    const auto reviewPrevious = [&] {
      session->seek(8.5, false);
      if (!QTest::qWaitFor([&] { return std::abs(position() - 8.5) < .01; }, 5000))
        return false;
      // Allow the independent decoder to prepare the target GOP.
      QTest::qWait(1250);
      session->step(false);
      return cached();
    };
    QVERIFY2(reviewPrevious(), "The test must enter cached-frame review");
    session->setOption("sub-delay", .25);
    QVERIFY(!cached());
    QTRY_VERIFY(std::abs(position() - (8.5 - 1.0 / 60)) < .01);
    QVERIFY(session->status().value("pause").toBool());
    QVERIFY(reviewPrevious());
    session->setOption("chapter", 1);
    QVERIFY(!cached());
    QTRY_VERIFY(std::abs(position() - 20.) < .05);
    session->togglePause();
    QTRY_VERIFY(position() > 20.1 && position() < 22.);
    QVERIFY(session->error().isEmpty());
  }
  void iconAlignment() {
    desktop_->preference("thumbnails", false);
    desktop_->navigate(small_);
    QTRY_VERIFY(idle() && desktop_->directory() == small_);
    QQmlComponent component(engine_.get());
    component.loadFromModule("FormaView.TestUI", "NavigationRail");
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    std::unique_ptr<QObject> object(component.createWithInitialProperties(
        {{"page", "assets"}, {"collapsed", true}}));
    auto *rail = qobject_cast<QQuickItem *>(object.get());
    QVERIFY(rail);
    rail->setParentItem(window_->contentItem());
    rail->setSize({56, 600});
    auto *brand = rail->findChild<QQuickItem *>("navigationBrand");
    QVERIFY(brand);
    const auto density = desktop_->preferences().value("density", "standard");
    const auto restore = qScopeGuard([&] { desktop_->preference("density", density); });
    for (const auto &mode : {"standard", "compact"}) {
      desktop_->preference("density", mode);
      QTRY_VERIFY(std::abs(brand->mapToItem(rail, {brand->width()/2, 0}).x()-28) < .01);
      QTRY_VERIFY(item("fileDelegate"));
      auto *row = item("fileDelegate");
      auto *icon = row->findChild<QQuickItem *>("fileTypeIcon");
      QVERIFY(icon && icon->isVisible());
      QTRY_VERIFY(std::abs(icon->mapToItem(row, {0, icon->height()/2}).y()-row->height()/2) < .01);
    }
    rail->setProperty("collapsed", false);
    rail->setWidth(200);
    QTRY_VERIFY(std::abs(brand->mapToItem(rail, {0, 0}).x()-20) < .01);
    evidence_["icon_alignment"] = "narrow rail centred; list icons centred in both densities; offscreen scaling is not native DPI acceptance";
  }
  void modelReferenceSkeletonPreview() {
#ifdef FORMAVIEW_MODEL_UI
    QTemporaryDir dir(root_ + "/reference-skeleton-XXXXXX");
    QVERIFY(dir.isValid());
    const auto originalSize = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(originalSize); });
    window_->resize(1420, 860);
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto writeRig = [&](const QString &path, int count) {
      QFile file(path);
      if (!file.open(QIODevice::WriteOnly)) return false;
      QDataStream out(&file);
      out.setByteOrder(QDataStream::LittleEndian);
      out.setFloatingPointPrecision(QDataStream::SinglePrecision);
      const auto name = [&](QByteArray value, int width) {
        value.resize(width, '\0');
        out.writeRawData(value.constData(), width);
      };
      name("ACTRHEAD", 20);
      out << qint32(1999801) << qint32(0) << qint32(0);
      name("REFSKELT", 20);
      out << qint32(1999801) << qint32(120) << qint32(count);
      for (int i = 0; i < count; ++i) {
        name(i ? "Child" : "Root", 64);
        out << qint32(0) << qint32(i ? 0 : count - 1) << qint32(i - 1)
            << 0.f << -0.f << 0.f << -1.f << (i ? 3.f : 0.f) << 0.f << 0.f
            << 0.f << 0.f << 0.f << 0.f;
      }
      return out.status() == QDataStream::Ok && file.size() == 64 + count * 120;
    };
    const auto open = [&](const QString &path) {
      desktop_->openPath(path);
      return QTest::qWaitFor([&] {
        return session->path() == path && !session->busy() && !session->preparing() &&
               (!session->error().isEmpty() || !session->frameError().isEmpty() ||
                (modelPanelsReady() && session->frame() && !session->frame()->vertices.empty()));
      }, 30000) && session->inspectable();
    };
    auto path = QDir::fromNativeSeparators(qEnvironmentVariable("FORMAVIEW_REVIEW_REFERENCE_PSKX"));
    if (path.isEmpty()) {
      path = dir.filePath("Reference.pskx");
      QVERIFY(writeRig(path, 1));
    }
    session->skeleton()->setWeightedOnly(true);
    session->skeleton()->setSearchText("no-match");
    QVERIFY2(open(path), qPrintable(session->error() + session->frameError()));
    QCOMPARE(session->bones().size(), 1);
    QCOMPARE(session->skeleton()->rowCount(), 1);
    QVERIFY(session->info().value("referenceSkeleton").toBool());
    QVERIFY(!session->info().contains("clipFps"));
    QVERIFY(!session->animated() && !session->canPlayAnimation() && session->meshes().isEmpty());
    const auto frame = session->frame();
    QVERIFY(frame->lines && frame->hasDisplayBounds && frame->worlds.size() == 1);
    QVERIFY(frame->displayHigh != frame->displayLow && frame->sourceTriangles == 0 && frame->clip == -1);
    for (const auto &v : frame->vertices)
      QVERIFY(std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z));
    const auto selection = session->skeletonSelection();
    QCOMPARE(selection["name"].toString(), session->bones().first());
    QCOMPARE(selection["world"].toList().size(), 16);
    QCOMPARE(selection["local"].toList().size(), 16);
    QVERIFY(!selection["inPalette"].toBool());
    QTRY_VERIFY(item("modelViewportNotice") && item("modelBoneTree") && item("modelSection_skeleton"));
    QVERIFY(!item("modelBoneHeat") && !item("modelModeTab1") && !item("modelNormals"));
    QVERIFY(!item("modelAnimationBarHost") && !item("modelInspectorTab2"));
    session->setMode(2);
    QCOMPARE(session->mode(), 0);
    QSignalSpy presented(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!presented.isEmpty());
    QVERIFY(window_->grabWindow().save(root_ + "/model-reference-pose.png"));
    session->clearSkeletonSelection();
    QVERIFY(session->skeletonSelection().isEmpty());
    session->selectSkeletonIndex(session->skeleton()->index(0, 0));
    QCOMPARE(session->skeletonSelection()["name"], selection["name"]);

    const auto pair = dir.filePath("TwoBones.PSK");
    QVERIFY(writeRig(pair, 2));
    QVERIFY2(open(pair), qPrintable(session->error() + session->frameError()));
    QCOMPARE(session->frame()->worlds.size(), 2U);
    const auto child = session->skeleton()->index(0, 0, session->skeleton()->index(0, 0));
    QVERIFY(child.isValid());
    session->selectSkeletonIndex(child);
    QTRY_VERIFY(session->inspectable() && session->renderedStateCurrent());
    QCOMPARE(session->skeletonSelection()["name"].toString(), "Child");
    QCOMPARE(session->skeletonSelection()["parentName"].toString(), "Root");
    QCOMPARE(session->frame()->worlds[1][3], 3.);
    QFile mesh(dir.filePath("Triangle.obj"));
    QVERIFY(mesh.open(QIODevice::WriteOnly));
    QVERIFY(mesh.write("v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n") > 0);
    mesh.close();
    QVERIFY2(open(mesh.fileName()), qPrintable(session->error() + session->frameError()));
    QTRY_VERIFY(item("modelModeTab1") && item("modelInspectorTab0") && !item("modelViewportNotice"));
    QVERIFY(!session->meshes().isEmpty() && session->skeletonSelection().isEmpty());
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelInspectorScrollDrag() {
#ifdef FORMAVIEW_MODEL_UI
    const auto path = requireFixture("FORMAVIEW_REVIEW_MULTI_FBX", true);
    if (path.isEmpty()) QSKIP("Requires a long list of animated FBX takes");
    QTest::failOnWarning(QRegularExpression(".*(ReferenceError|TypeError|Binding loop detected|Unable to assign).*"));
    const auto original = window_->size();
    const auto appearance = desktop_->preferences().value("appearance", "light");
    const auto restore = qScopeGuard([&] {
      desktop_->clearAsset();
      desktop_->preference("appearance", appearance);
      window_->resize(original);
    });
    desktop_->preference("appearance", "dark");
    window_->resize(1380, 720);
    desktop_->openPath(path);
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == path && !session->busy() && session->frame() &&
                             session->inspectable() && modelPanelsReady(), 90000);
    QTRY_VERIFY(item("animClip") && item("animClip")->isEnabled() && item("modelSceneScroll"));
    auto *choice = item("animClip");
    if (choice->property("count").toInt() <= 10) QSKIP("Clip list fits in the popup");
    auto *scene = item("modelSceneScroll");
    auto *column = item("modelSceneColumn");
    auto *expand = item("modelNodeMatrices");
    QVERIFY(column && expand);
    expand->setProperty("checked", true);
    QTRY_VERIFY(item("modelSceneScrollBar"));
    auto *bar = item("modelSceneScrollBar");
    QTRY_VERIFY(column->mapRectToScene(column->boundingRect()).right() <= bar->mapToScene({0, 0}).x() + 1);
    auto *view = scene->property("contentItem").value<QQuickItem *>();
    QVERIFY(view);
    waitForLayoutFrame();
    QTest::mouseClick(window_, Qt::LeftButton, {}, choice->mapToScene(choice->boundingRect().center()).toPoint());
    QTRY_VERIFY(item("animClipPopupList") && item("animClipScrollBar"));
    const int selected = choice->property("currentIndex").toInt();
    dragVerticalBar(item("animClipScrollBar"), item("animClipPopupList"));
    QCOMPARE(choice->property("currentIndex").toInt(), selected);
    QCOMPARE(session->clipIndex(), selected);
    QTRY_VERIFY(item("animClipPopupList"));
    QVERIFY(window_->grabWindow().save(root_ + "/animation-scroll.png"));
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!item("animClipPopupList"));
    dragVerticalBar(bar, view);
    view->setProperty("contentY", view->property("originY"));
    const auto checkTree = [&](const char *treeName, const char *barName) {
      QTRY_VERIFY(item(treeName));
      auto *tree = item(treeName);
      QVERIFY(QMetaObject::invokeMethod(tree, "expandRecursively", Q_ARG(int, -1), Q_ARG(int, -1)));
      QTRY_VERIFY(tree->property("rows").toInt() > 0);
      if (tree->property("rows").toInt() * 32 <= tree->height()) return;
      QTRY_VERIFY(item(barName));
      auto *rail = item(barName);
      dragVerticalBar(rail, tree);
      QTRY_VERIFY(tree->property("contentWidth").toReal() <= tree->width() - rail->width() + 1);
    };
    checkTree("modelSceneTree", "modelSceneTreeBar");
    QTRY_VERIFY(view->property("atYBeginning").toBool());
    auto *skeletonTab = item("modelInspectorTab1");
    QVERIFY(skeletonTab);
    QTest::mouseClick(window_, Qt::LeftButton, {},
                      skeletonTab->mapToScene(skeletonTab->boundingRect().center()).toPoint());
    checkTree("modelBoneTree", "modelBoneTreeBar");
#else
    QSKIP("Model UI is disabled");
#endif
  }

  void modelFbxStackPlayback() {
#ifdef FORMAVIEW_MODEL_UI
    const auto path = requireFixture("FORMAVIEW_REVIEW_MULTI_FBX", true);
    if (path.isEmpty()) QSKIP("Requires a multi-stack FBX with playable first, middle and last takes");
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto originalSize = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(originalSize); });
    window_->resize(1500, 900);
    QElapsedTimer clock;
    clock.start();
    desktop_->openPath(path);
    QVERIFY2(QTest::qWaitFor([&] {
      return session->path() == path && !session->busy() &&
             (!session->error().isEmpty() || !session->frameError().isEmpty() ||
              (modelPanelsReady() && session->inspectable() && session->frame()));
    }, 90000), "Opening multi-stack FBX timed out");
    QVERIFY2(session->inspectable(), qPrintable(session->error() + session->frameError()));
    const int count = static_cast<int>(session->clips().size());
    qInfo() << "FBX preview:" << count << "clips, first frame in" << clock.elapsed() << "ms";
    QVERIFY(count >= 2 && session->hasPlayableAnimation());
    QTRY_VERIFY(item("modelAnimationBarHost") && item("animClip"));
    QPointer<ModelView> view = window_->findChild<ModelView *>("modelViewport");
    QVERIFY(view && view->isVisible());
    for (int clip : {0, count / 2, count - 1}) {
      QVERIFY(QMetaObject::invokeMethod(item("animClip"), "activated", Q_ARG(int, clip)));
      QTRY_COMPARE(session->clipIndex(), clip);
      QVERIFY(session->canPlayAnimation() && !session->playing());
      const auto info = session->clipInfo();
      QTRY_COMPARE(item("animClip")->property("currentText").toString(), info["name"].toString());
      const auto prefix = item("animClip")->property("sharedPrefix").toString();
      QCOMPARE(prefix + item("animClip")->property("displayText").toString(), info["name"].toString());
      const auto start = info["start"].toDouble();
      const auto end = info["end"].toDouble();
      const auto mid = (start + end) * .5;
      session->seek(mid);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame() && session->frame()->clip == clip &&
                               std::abs(session->frame()->seconds - mid) < 1e-6, 15000);
      QVERIFY(session->frameError().isEmpty());
      QVERIFY(view);
      view->fit(); // Frame the sampled pose, including clips with large root motion.
      QSignalSpy presented(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!presented.isEmpty());
      QVERIFY(window_->grabWindow().save(root_ + QString("/model-stack-%1.png").arg(clip)));
      session->seek(end);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame() && std::abs(session->frame()->seconds - end) < 1e-6, 15000);
    }
    session->setClipIndex(0);
    session->setLoop(true);
    session->togglePlay();
    QTRY_VERIFY_WITH_TIMEOUT(session->playing() && session->frame() && session->frame()->clip == 0 &&
                             session->frame()->seconds > session->clipInfo()["start"].toDouble(), 10000);
    session->togglePlay();
    QVERIFY(session->frameError().isEmpty());
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelAnimationCapability() {
#ifdef FORMAVIEW_MODEL_UI
    ModelAnimationClip valid;
    valid.start = -1; valid.end = 1; valid.fps = 30;
    QVERIFY(valid.playable());
    auto clip = valid; clip.end = clip.start; QVERIFY(!clip.playable());
    clip = valid; clip.end = -2; QVERIFY(!clip.playable());
    clip = valid; clip.start = std::numeric_limits<double>::quiet_NaN(); QVERIFY(!clip.playable());
    clip = valid; clip.end = std::numeric_limits<double>::infinity(); QVERIFY(!clip.playable());
    clip = valid; clip.fps = 0; QVERIFY(!clip.playable());
    clip = valid; clip.fps = std::numeric_limits<double>::infinity(); QVERIFY(!clip.playable());
    clip = valid; clip.hasAnimatedChannels = false; QVERIFY(!clip.playable());
    clip = valid; clip.start = -std::numeric_limits<double>::max();
    clip.end = std::numeric_limits<double>::max(); QVERIFY(!clip.playable());
    ModelDocument mixed;
    mixed.nativeAnimated = true;
    mixed.worldAt = [](std::size_t, double) { return std::vector<formaview::Matrix4>{}; };
    auto pose = valid; pose.end = pose.start;
    mixed.animationClips = {pose, valid};
    QCOMPARE(mixed.firstPlayableAnimation(), 1);
    mixed.animationClips = {pose};
    QCOMPARE(mixed.firstPlayableAnimation(), -1);
    mixed.animationClips.clear();
    QCOMPARE(mixed.firstPlayableAnimation(), -1);
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelSwitchDuringAssetPublication() {
#ifdef FORMAVIEW_MODEL_UI
    const auto folder = requireFixture("FORMAVIEW_PLAYBACK_FIXTURES", true);
    if (folder.isEmpty()) QSKIP("Requires the animated and static glTF playback fixtures");
    const QDir samples(folder);
    const QStringList paths{samples.filePath("animated.gltf"), samples.filePath("static.gltf")};
    Desktop browser;
    int opened = 0;
    const auto connection = connect(&browser, &Desktop::changed, this, [&] {
      if (opened == 20 || browser.asset().value("path").toString() != paths[opened % 2]) return;
      if (++opened < 20) browser.openPath(paths[opened % 2]);
    });
    const auto cleanup = qScopeGuard([&] { disconnect(connection); });
    browser.openPath(paths.first());
    QTRY_COMPARE_WITH_TIMEOUT(opened, 20, 30000);
    auto *model = qobject_cast<ModelSession *>(browser.model());
    QTRY_VERIFY_WITH_TIMEOUT(model->path() == paths.last() && model->inspectable(), 30000);
#else
    QSKIP("Model UI is disabled");
#endif
  }

  void modelSwitchDuringDocumentNotification() {
#ifdef FORMAVIEW_MODEL_UI
    if (qEnvironmentVariableIsEmpty("FORMAVIEW_PLAYBACK_FIXTURES"))
      QSKIP("Requires the animated and static glTF playback fixtures");
    const QDir samples(requireFixture("FORMAVIEW_PLAYBACK_FIXTURES"));
    ModelSession session;
    int landed = 0;
    QStringList paths{samples.filePath("animated.gltf"), samples.filePath("static.gltf")};
    connect(&session, &ModelSession::documentChanged, &session, [&] {
      if (!session.available() || session.busy()) return;
      QCOMPARE(session.path(), paths[landed % 2]);
      if (++landed == 20) return;
      if (session.canPlayAnimation()) session.togglePlay();
      session.setMode(1);
      session.open(paths[landed % 2]);
    });
    session.open(paths.front());
    QTRY_COMPARE_WITH_TIMEOUT(landed, 20, 15000);
    QTRY_VERIFY(session.inspectable());
    session.clear();
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelGpuSwitchPlaybackStress() {
#ifdef FORMAVIEW_MODEL_UI
    const auto fbx = requireFixture("FORMAVIEW_REVIEW_ANIMATED_MODEL", true);
    const auto psk = requireFixture("FORMAVIEW_PSK_TARGET", true);
    const auto psa = requireFixture("FORMAVIEW_PSK_PSA", true);
    const auto folder = requireFixture("FORMAVIEW_PLAYBACK_FIXTURES", true);
    if (fbx.isEmpty() || psk.isEmpty() || psa.isEmpty() || folder.isEmpty())
      QSKIP("Requires real animated FBX, PSK/PSA and glTF playback fixtures");
    const bool gpu = qEnvironmentVariable("FORMAVIEW_SKINNING") != "cpu";
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    const auto cleanup = qScopeGuard([&] { desktop_->clearAsset(); });
    const QStringList paths{fbx, QDir(folder).filePath("static.gltf"),
                            psk, QDir(folder).filePath("animated.gltf")};
    QPointer<QQuickItem> inspector;
    for (int cycle = 0; cycle < 6; ++cycle) {
      for (const auto &path : paths) {
        desktop_->openPath(path);
        QTRY_VERIFY_WITH_TIMEOUT(session->path() == path && session->inspectable() && modelPanelsReady(), 30000);
        if (cycle == 0 && path == paths.front()) inspector = item("modelInspector");
        QVERIFY(inspector);
        QCOMPARE(item("modelInspector"), inspector.data());
        if (path == psk) {
          session->attachExternalAnimation(psa);
          QTRY_VERIFY_WITH_TIMEOUT(!session->externalBusy() && session->canPlayAnimation(), 30000);
        }
        if (session->canPlayAnimation()) {
          QTRY_VERIFY_WITH_TIMEOUT(session->frame() && !session->preparing(), 30000);
          if (gpu) {
            QTRY_VERIFY_WITH_TIMEOUT(session->frame()->geometry && session->frame()->geometry->skin, 30000);
          } else {
            QVERIFY(!session->frame()->geometry);
          }
          session->setLoop(true);
          session->seek(0);
          if (!session->playing()) session->togglePlay();
          QTRY_VERIFY_WITH_TIMEOUT(session->time() > .05, 15000);
          QSignalSpy presented(window_, &QQuickWindow::frameSwapped);
          window_->update();
          QTRY_VERIFY(presented.size() >= 3);
          QVERIFY2(session->frameError().isEmpty(), qPrintable(session->frameError()));
          if (gpu) QVERIFY(session->frame()->geometry && session->frame()->geometry->skin);
          // Open the next asset while this animation is still playing.
        } else {
          QVERIFY(!session->playing());
        }
        qInfo() << "switch/playback" << cycle << QFileInfo(path).fileName() << (gpu ? "GPU" : "CPU");
      }
    }
    evidence_["model_switch_playback"] = QJsonObject{{"openings", 24}, {"gpu", gpu},
      {"samples", QJsonArray::fromStringList(paths)}, {"externalAnimation", psa}};
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelAnimationInspectorControls() {
#ifdef FORMAVIEW_MODEL_UI
    const auto asset = requireFixture("FORMAVIEW_REVIEW_ANIMATED_MODEL", true);
    if (asset.isEmpty()) QSKIP("Requires a playable animated model");
    const auto originalSize = window_->size();
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); window_->resize(originalSize); });
    window_->resize(1420, 860);
    desktop_->openPath(asset);
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == asset && session->inspectable() && session->canPlayAnimation() && modelPanelsReady(), 30000);
    auto click = [&](const char *name) {
      QTRY_VERIFY(item(name) && item(name)->isEnabled());
      QSignalSpy presented(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!presented.isEmpty());
      auto *button = item(name);
      QTest::mouseClick(window_, Qt::LeftButton, {}, button->mapToScene(button->boundingRect().center()).toPoint());
    };
    if (!session->bindings().isEmpty()) {
      click("modelSection_skeleton");
      QTRY_VERIFY_WITH_TIMEOUT(session->frame() && session->frame()->selectionVertices > 0, 10000);
      QVERIFY(window_->grabWindow().save(root_ + "/model-skeleton-overlay.png"));
      const auto firstBone = session->skeleton()->index(0, 0);
      QVERIFY(firstBone.isValid());
      session->selectSkeletonIndex(firstBone);
      QTRY_VERIFY(!session->skeletonSelection().value("id").toString().isEmpty());
      click("modelClearBoneSelection");
      QTRY_VERIFY(session->skeletonSelection().value("id").toString().isEmpty());
    }
    click("modelSection_animation");
    QTRY_VERIFY(item("motionSpeed") && item("motionClipChoice"));
    QTRY_COMPARE(item("motionClipChoice")->property("currentIndex").toInt(), session->clipIndex());
    for (const auto *name : {"motionClipChoice", "animClip"}) {
      const int clip = session->clipIndex();
      if (!session->playing()) session->togglePlay();
      QTRY_VERIFY(session->playing());
      QTRY_VERIFY(session->time() > session->clipInfo().value("start").toDouble());
      QVERIFY(QMetaObject::invokeMethod(item(name), "activated", Q_ARG(int, clip)));
      QTRY_VERIFY(!session->playing());
      QTRY_COMPARE(session->time(), session->clipInfo().value("start").toDouble());
    }
    QTRY_VERIFY(item("motionGroundGrid"));
    click("motionGroundGrid");
    QTRY_VERIFY(item("modelGroundGrid")->property("checked").toBool());
    click("modelGroundGrid");
    QTRY_VERIFY(!item("motionGroundGrid")->property("checked").toBool());
    QTRY_COMPARE(item("motionClipChoice")->property("currentIndex").toInt(), session->clipIndex());
    auto *speed = item("motionSpeed");
    speed->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
    QTest::keyClick(window_, Qt::Key_2);
    QTest::keyClick(window_, Qt::Key_Return);
    QTRY_COMPARE(session->speed(), 2.);
    QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
    QTest::keyClick(window_, Qt::Key_0);
    QTest::keyClick(window_, Qt::Key_Return);
    QVERIFY(speed->property("invalid").toBool());
    QCOMPARE(session->speed(), 2.);
    QTest::keyClick(window_, Qt::Key_Escape);
    QCOMPARE(speed->property("text").toString(), QString("2.00"));
    if (session->playing()) session->togglePlay();
    click("animPlay");
    QTRY_VERIFY(session->playing());
    click("animStepForward");
    QTRY_VERIFY(!session->playing());
    click("animPlay");
    QTRY_VERIFY(session->playing());
    auto *slider = item("animScrubber");
    QVERIFY(slider);
    QTest::mouseClick(window_, Qt::LeftButton, {}, slider->mapToScene(slider->boundingRect().center()).toPoint());
    QTRY_VERIFY(!session->playing());
    const auto paused = session->time();
    QTest::qWait(120);
    QCOMPARE(session->time(), paused);
    QVERIFY(window_->grabWindow().save(root_ + "/model-animation-inspector.png"));
    click("modelModeTab3");
    QTRY_VERIFY(item("modelSectionLegend") && !item("motionSpeed"));
    QVERIFY(window_->grabWindow().save(root_ + "/model-lod-legend.png"));
    session->setCollisionMode(2);
    QTRY_VERIFY(session->inspectable());
    if (session->info().value("visibleMeshes").toInt() == 0) {
      const int hiddenMesh = session->meshIndex();
      QVERIFY(session->classification().value("hiddenByCollision").toBool());
      click("modelLodMeshAction");
      QTRY_VERIFY(session->inspectable() && session->info().value("visibleMeshes").toInt() > 0);
      QCOMPARE(session->meshIndex(), hiddenMesh);
      QCOMPARE(session->collisionMode(), 1);
      QVERIFY(!session->classification().value("hiddenByCollision").toBool());
      session->setCollisionMode(2);
      QTRY_VERIFY(session->inspectable());
      click("modelShowAvailableMeshes");
      QTRY_VERIFY(session->inspectable() && session->info().value("visibleMeshes").toInt() > 0);
    }
    click("modelModeTab0");
    QTRY_VERIFY(!item("modelSectionLegend"));
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelAnimationAvailability() {
#ifdef FORMAVIEW_MODEL_UI
    try {
    const QDir samples(requireFixture("FORMAVIEW_PLAYBACK_FIXTURES"));
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    const auto open = [&](const QString &name) {
      const auto path = samples.filePath(name);
      if (!QFileInfo::exists(path)) return false;
      desktop_->openPath(path);
      return QTest::qWaitFor([&] {
        const auto frame = session->frame();
        const auto geometry = frame && frame->geometry ? frame->geometry : frame;
        return session->path() == path && !session->busy() && !session->preparing() &&
               modelPanelsReady() && geometry && !geometry->vertices.empty();
      }, 30000) && session->inspectable() && session->frameError().isEmpty();
    };
    for (const auto *name : {"static.gltf", "single-key.gltf", "placeholder-zero.fbx", "placeholder-range.fbx"}) {
      QVERIFY2(open(name), qPrintable(session->error()+session->frameError()));
      QVERIFY(!session->hasPlayableAnimation());
      QVERIFY(!session->canPlayAnimation());
      auto *bar = window_->findChild<QQuickItem *>("modelAnimationBarHost");
      QVERIFY(bar && !bar->isVisible());
      auto *view = item("modelViewport");
      QVERIFY(view);
      const auto time = session->time();
      for (int i=0; i<3; ++i) {
        session->togglePlay(); session->stepFrame(1); session->stepFrame(-1); session->seek(100);
        view->forceActiveFocus(); QTest::keyClick(window_, Qt::Key_Space);
      }
      QTest::qWait(60);
      QVERIFY(!session->playing());
      QCOMPARE(session->time(), time);
      QVERIFY(session->frameError().isEmpty());
      QVERIFY(window_->grabWindow().save(root_ + "/no-animation-" + name + ".png"));
    }
    QVERIFY(session->canAttachExternalAnimation());
    QVERIFY(item("animExternalAttach"));
    auto *animationSection = item("modelSection_animation");
    QVERIFY(animationSection && animationSection->isEnabled());
    QTest::mouseClick(window_, Qt::LeftButton, {}, animationSection->mapToScene(animationSection->boundingRect().center()).toPoint());
    QTRY_VERIFY(item("motionAttach") && item("motionClipChoice"));
    QVERIFY(!item("animPlay"));
    session->attachExternalAnimation(samples.filePath("invalid.fbx"));
    QTRY_VERIFY(!session->externalBusy());
    QCOMPARE(session->externalInfo().value("status").toString(), "refused");
    auto *diagnosticBar = window_->findChild<QQuickItem *>("modelAnimationBarHost");
    QTRY_VERIFY(diagnosticBar && diagnosticBar->isVisible());
    QVERIFY(item("animExternalStatus"));
    QVERIFY(!item("animPlay"));
    QVERIFY(!item("animScrubber"));
    QVERIFY(window_->grabWindow().save(root_ + "/no-animation-real-diagnostic.png"));
    QVERIFY2(open("mixed.gltf"), qPrintable(session->error()+session->frameError()));
    QCOMPARE(session->clipIndex(), 1); // Keep source indices; skip the one-key pose at landing.
    QVERIFY(session->hasPlayableAnimation() && session->canPlayAnimation());
    auto *bar = window_->findChild<QQuickItem *>("modelAnimationBarHost");
    QVERIFY(bar && bar->isVisible());
    bar->setProperty("collapsed", false);
    session->togglePlay();
    QTRY_VERIFY(session->time() > 0.01);
    session->setClipIndex(0);
    QVERIFY(!session->playing() && !session->canPlayAnimation());
    QVERIFY(bar->isVisible());
    auto *choice = item("animClip");
    QVERIFY(choice && choice->isEnabled());
    session->togglePlay(); session->seek(0.5); session->stepFrame(1);
    QVERIFY(!session->playing()); QCOMPARE(session->time(), 0.);
    session->setClipIndex(1);
    QVERIFY(session->canPlayAnimation());
    session->seek(.5);
    QCOMPARE(session->time(), .5);
    session->stepFrame(-1);
    QCOMPARE(session->time(), 0.);
    QVERIFY(window_->grabWindow().save(root_ + "/animation-restored.png"));
    session->togglePlay();
    QVERIFY2(open("static.gltf"), qPrintable(session->error()+session->frameError())); // Static landing stops the old clock.
    QVERIFY(!session->playing());
    QVERIFY(!item("modelAnimationBarHost"));
    QVERIFY2(open("animated.gltf"), qPrintable(session->error()+session->frameError()));
    QVERIFY(item("modelAnimationBarHost") && session->canPlayAnimation());
    session->togglePlay(); QTRY_VERIFY(session->time() > 0.01);
    session->togglePlay();
    QVERIFY2(open("animated.fbx"), qPrintable(session->error()+session->frameError()));
    QVERIFY(session->canPlayAnimation());
    session->togglePlay(); QTRY_VERIFY(session->time() > 0.01);
    session->togglePlay();
    QVERIFY(session->frameError().isEmpty());
    const auto animatedFbx = formaview::skeletal::FbxDocument::read(
        std::filesystem::path(samples.filePath("animated.fbx").toStdWString()));
    QVERIFY(animatedFbx.data().clips.front().hasAnimatedChannels);
    QVERIFY(animatedFbx.evaluate(0, 0).world != animatedFbx.evaluate(0, .5).world);
    const auto source = formaview::skeletal::FbxDocument::read(
        std::filesystem::path(samples.filePath("placeholder-zero.fbx").toStdWString()));
    QVERIFY(!source.data().clips.front().hasAnimatedChannels);
    QVERIFY_THROWS_EXCEPTION(formaview::skeletal::Failure, (void)source.evaluate(0, 1.0));
    session->open(samples.filePath("invalid.fbx"));
    QTRY_VERIFY(!session->busy());
    QVERIFY(!session->error().isEmpty()); // Genuine read errors remain visible.
    for (const auto &name : {QStringLiteral("single-key.psa"), QStringLiteral("animated.psa")}) {
      const auto path = samples.filePath(name);
      desktop_->openPath(path);
      QTRY_VERIFY_WITH_TIMEOUT(session->path() == path && !session->busy() && !session->preparing(), 15000);
      QVERIFY2(session->inspectable(), qPrintable(session->error()+session->frameError()));
      const auto playable = name == "animated.psa";
      QCOMPARE(session->canPlayAnimation(), playable);
      session->togglePlay();
      QCOMPARE(session->playing(), playable);
      if (playable) session->togglePlay();
      else {
        QVERIFY(item("animReferenceStatus"));
        QVERIFY(item("animPairingMenuButton"));
        QVERIFY(!item("animPlay"));
        QVERIFY(!item("animScrubber"));
      }
    }
#ifdef FORMAVIEW_TEST_ABC
    const auto singleCache = root_ + "/single-animation-sample.abc";
    writeAbc(singleCache, 1, false);
    desktop_->openPath(singleCache);
    QTRY_VERIFY_WITH_TIMEOUT(session->geometryCache() && !session->busy() && !session->preparing(), 15000);
    QCOMPARE(session->cacheInfo().value("samples").toInt(), 1);
    QTRY_VERIFY(item("modelCacheTimelineHost"));
    QVERIFY(!item("modelAnimationBarHost"));
    QVERIFY(item("cachePlay") && !item("cachePlay")->isEnabled());
    session->togglePlay(); session->stepFrame(1); session->seek(1.);
    QVERIFY(!session->playing());
    QCOMPARE(session->time(), session->cacheInfo().value("start").toDouble());
#endif
    evidence_["animation_availability"] = "no clips, one-key pose, zero/positive-range curve-less FBX; hidden bar, direct/Space guards, mixed source indices/clip recovery, static landing stops resume; genuine read/range errors retained; offscreen CPU state/layout only";
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void desktopQuickNavigation() {
    QString target = root_ + "/OneDrive/重定向桌面";
    QVERIFY(QDir().mkpath(target));
    Desktop probe(nullptr, [&] { return target; });
    const auto settled = [&] { return !probe.busy() && probe.activeTasks() == 0; };
    probe.navigate(small_);
    QTRY_VERIFY(settled());
    QCOMPARE(probe.directory(), small_);
    probe.select(0, Qt::ControlModifier);
    probe.saveView(3);
    const auto selection = probe.currentIndex();
    const auto revision = probe.sessionRevision();
    for (int i = 0; i < 3; ++i) probe.navigateDesktop();
    QTRY_VERIFY(settled());
    QCOMPARE(probe.directory(), target);
    QCOMPARE(probe.sessionRevision(), revision);
    QVERIFY(probe.error().isEmpty());
    probe.history(-1);
    QTRY_VERIFY(settled());
    QCOMPARE(probe.directory(), small_); // Repeat clicks did not duplicate history.
    QCOMPARE(probe.currentIndex(), selection);
    QCOMPARE(probe.selectedCount(), 1);
    QCOMPARE(probe.scrollPosition(), 3.);
    probe.history(1);
    QTRY_VERIFY(settled());
    const auto landed = probe.directory();
    const auto back = probe.canBack(), forward = probe.canForward();
    target += "/不存在";
    probe.navigateDesktop();
    QTRY_VERIFY(settled());
    QVERIFY(!probe.error().isEmpty());
    QCOMPARE(probe.requested(), target);
    QCOMPARE(probe.directory(), landed);
    QCOMPARE(probe.canBack(), back);
    QCOMPARE(probe.canForward(), forward);
    target.clear();
    probe.navigateDesktop();
    QVERIFY(probe.error().contains("Desktop directory unavailable"));
    QCOMPARE(probe.directory(), landed);
    QCOMPARE(probe.canBack(), back);
    QCOMPARE(probe.canForward(), forward);

    probe.navigate(fixture_);
    QVERIFY(probe.busy());
    const auto scanId = probe.tasks().front().toMap().value("id").toString();
    probe.navigateDesktop(); // Empty resolver replaces an in-flight 10024-entry scan.
    QVERIFY(!probe.busy());
    QTRY_VERIFY(settled());
    QCOMPARE(probe.directory(), landed);
    QVERIFY(probe.error().contains("Desktop directory unavailable"));
    const auto taskRows = probe.tasks();
    const auto cancelled = std::find_if(taskRows.cbegin(), taskRows.cend(),
        [&](const auto &row) { return row.toMap().value("id").toString() == scanId; });
    QVERIFY(cancelled != taskRows.cend());
    QVERIFY(cancelled->toMap().value("cancelRequested").toBool());
    QVERIFY(cancelled->toMap().value("terminal").toBool());

    // Production resolver and the real QML keyboard entry, read-only directory scan.
    desktop_->navigate(small_);
    QTRY_VERIFY(idle());
    auto *button = item("navigateDesktopButton");
    QVERIFY(button);
    QTRY_VERIFY(!button->property("hint").toString().isEmpty());
    const auto currentSession = desktop_->sessionRevision();
    button->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Space);
    QTRY_VERIFY(idle());
    const auto realDesktop = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
    QVERIFY(!realDesktop.isEmpty());
    QCOMPARE(desktop_->directory(), QDir::cleanPath(QDir::fromNativeSeparators(realDesktop)));
    QCOMPARE(desktop_->sessionRevision(), currentSession);
    QVERIFY(desktop_->error().isEmpty());
    desktop_->history(-1);
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->directory(), small_);
    QVERIFY(window_->grabWindow().save(root_ + "/desktop-navigation.png"));
    evidence_["desktop_navigation"] = "Known Folder Desktop via QStandardPaths, real QML Space activation, redirected Unicode resolver fixture, duplicate clicks, back/forward view restoration, missing/empty resolver errors preserve directory/history; no OS Known Folder settings changed";
  }
  void fileViewPreferenceCompatibility() {
    const auto saved = QSettings{}.value("preferences");
    const auto restore = qScopeGuard([&] { QSettings{}.setValue("preferences", saved); });
    for (const auto legacy : {false, true}) {
      QSettings{}.setValue("preferences", QVariantMap{{"thumbnails", legacy}});
      Desktop migrated;
      QCOMPARE(migrated.preferences().value("fileViewMode").toString(), legacy ? "thumbnails" : "list");
      migrated.preference("fileViewMode", "tiles");
      Desktop restarted;
      QCOMPARE(restarted.preferences().value("fileViewMode").toString(), "tiles");
      QVERIFY(!restarted.preferences().value("thumbnails").toBool());
      restarted.preference("fileViewMode", "unknown");
      QCOMPARE(restarted.preferences().value("fileViewMode").toString(), "tiles");
      restarted.preference("thumbnails", false);
      QCOMPARE(restarted.preferences().value("fileViewMode").toString(), "list");
    }
    QSettings{}.setValue("preferences", QVariantMap{{"fileViewMode", "invalid"}, {"thumbnails", true}});
    Desktop invalid;
    QCOMPARE(invalid.preferences().value("fileViewMode").toString(), "thumbnails");
    QSettings{}.setValue("preferences", QVariantMap{});
    Desktop defaults;
    QCOMPARE(defaults.preferences().value("fileViewMode").toString(), "list");
  }
  void fileViewModes() {
    desktop_->navigate(fixture_);
    desktop_->filter("", 0, 0);
    QTRY_VERIFY(idle() && desktop_->count() == 10024);
    desktop_->select(0, Qt::ControlModifier);
    const auto index = desktop_->currentIndex();
    const auto selection = desktop_->selectedCount();
    auto *pane = item("filesPane");
    auto *choice = item("fileViewChoice");
    QVERIFY(pane && choice);
    const auto oldWidth = desktop_->preferences().value("fileWidth", 236);
    const auto restore = qScopeGuard([&] {
      desktop_->preference("fileWidth", oldWidth);
      desktop_->preference("fileViewMode", "list");
    });
    for (const auto width : {176, 600}) {
      desktop_->preference("fileWidth", width);
      for (const auto &mode : {"list", "thumbnails", "tiles"}) {
        desktop_->preference("fileViewMode", mode);
        QTRY_COMPARE(pane->property("viewMode").toString(), QString(mode));
        auto *view = item(QString(mode) == "list" ? "fileList" : "fileGrid");
        QVERIFY(view);
        QTRY_COMPARE(view->property("count").toInt(), 10024);
        QTRY_VERIFY(delegateCount(pane) > 0 && delegateCount(pane) < 150);
        QVERIFY(choice->width() <= pane->width()-19);
        // Workspace clamps persisted widths to 220..400 (pane excludes spacing).
        QVERIFY(pane->width() >= 210 && pane->width() <= 400);
        if (QString(mode) == "tiles")
          QCOMPARE(pane->property("columns").toInt(), width == 176 ? 1 : 2);
        QCOMPARE(desktop_->currentIndex(), index);
        QCOMPARE(desktop_->selectedCount(), selection);
        desktop_->saveView(9000);
        QMetaObject::invokeMethod(pane, "restore");
        QTRY_VERIFY(view->property("contentY").toDouble() > 100000);
        QMetaObject::invokeMethod(pane, "remember");
        QVERIFY(std::abs(desktop_->scrollPosition()-9000) < .1);
        QVERIFY(window_->grabWindow().save(root_ + "/file-view-" + mode + "-" + QString::number(width) + ".png"));
      }
    }
    desktop_->preference("fileViewMode", "list");
    choice->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Down);
    QTRY_COMPARE(desktop_->preferences().value("fileViewMode").toString(), "thumbnails");
    QTest::keyClick(window_, Qt::Key_Down);
    QTRY_COMPARE(desktop_->preferences().value("fileViewMode").toString(), "tiles");
    auto *grid = item("fileGrid");
    QVERIFY(grid);
    desktop_->select(0, Qt::ControlModifier);
    grid->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Down, Qt::ControlModifier);
    QCOMPARE(desktop_->currentIndex(), pane->property("columns").toInt());
    const auto current = desktop_->currentIndex();
    desktop_->setLanguage("en");
    QTRY_COMPARE(choice->property("displayText").toString(), "Tiles");
    QCOMPARE(desktop_->currentIndex(), current);
    QCOMPARE(desktop_->preferences().value("fileViewMode").toString(), "tiles");
    desktop_->setLanguage("zh-CN");
    evidence_["file_views"] = "legacy migration, persistence, invalid values, 3 modes at persisted 176/600 widths (Workspace clamps 220..400; pane 216/396), tiles 1/2 columns, 10024 rows virtualized, logical scroll restore, keyboard choice/grid, translation stability";
  }
  void filesPaneSplitterCanBeDraggedAndPersistsWidth() {
    window_->resize(1600, 900);
    QVERIFY(QMetaObject::invokeMethod(item("workspace"), "navigate", Q_ARG(QVariant, "assets")));
    desktop_->preference("fileWidth", 236);
    desktop_->preference("filesVisible", true);
    auto *files = item("filesPane");
    auto *handle = item("filesPaneSplitterMouseArea");
    QVERIFY(files);
    QTRY_VERIFY(handle && handle->isVisible() && handle->width() >= 14);
    window_->requestActivate();
    QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
    QTRY_COMPARE(qRound(files->width()), 236);
    const auto start = handle->mapToScene({handle->width()/2, handle->height()/2}).toPoint();
    QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(window_, start + QPoint(80, 0), 30);
    QTRY_COMPARE(qRound(files->width()), 316);
    QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, start + QPoint(80, 0));
    QTRY_COMPARE(desktop_->preferences().value("fileWidth").toInt(), 316);
  }
  void scanSortFilterAndSelection() {
    auto time = QElapsedTimer{};
    time.start();
    desktop_->navigate(fixture_);
    QTRY_COMPARE_WITH_TIMEOUT(desktop_->count(), 10024, 30000);
    QTRY_VERIFY(idle());
    evidence_["directory_complete_ms"] = time.elapsed();
    const auto delegates = delegateCount(window_->contentItem());
    evidence_["delegates_for_10024_items"] = delegates;
    QVERIFY(delegates > 0 && delegates < 100);
    auto *model = desktop_->files();
    QCOMPARE(model->index(2, 0).data(FileList::Name).toString(),
             QString("asset2.obj"));
    desktop_->select(2);
    QTRY_COMPARE(desktop_->asset().value("name").toString(),
                 QString("asset2.obj"));
    const auto session = desktop_->sessionRevision();
    desktop_->select(3, Qt::ControlModifier);
    QCOMPARE(desktop_->selectedCount(), 2);
    QCOMPARE(desktop_->sessionRevision(), session);
    desktop_->filter("图片", 1, 0);
    QTRY_COMPARE(desktop_->count(), 24);
    QTRY_VERIFY(idle());
    desktop_->filter("", 0, 1);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
    QVERIFY(model->index(0, 0).data(FileList::Name).toString() !=
            QString("asset0.obj"));
    desktop_->filter("", 0, 0);
    QTRY_VERIFY(idle());
    save("01-files");
  }
  void folderMenuIsolationAndPaths() {
    const auto base = root_ + "/目录导航/Model";
    const auto texture = base + "/克劳德/Texture";
    QVERIFY(QDir().mkpath(texture));
    QVERIFY(QDir().mkpath(base + "/场景"));
    QVERIFY(QDir().mkpath(base + "/道具"));
    desktop_->navigate(small_);
    QTRY_COMPARE(desktop_->directory(), small_);
    QTRY_VERIFY(idle());
    desktop_->select(0);
    QTRY_VERIFY(!desktop_->asset().isEmpty());
    QTRY_VERIFY(idle());
    const auto session = desktop_->sessionRevision();
    const auto selection = desktop_->currentIndex();
    for (int i = 0; i < 64 && desktop_->tasks().size() < 64; ++i) {
      desktop_->refresh();
      QTRY_VERIFY(idle());
    }
    const auto tasks = desktop_->tasks();
    QCOMPARE(tasks.size(), 64);
    desktop_->saveView(3);
    desktop_->listFolders(base);
    QTRY_VERIFY(!desktop_->folderMenu().value("busy").toBool());
    QCOMPARE(desktop_->folderMenu().value("entries").toList().size(), 3);
    QCOMPARE(desktop_->directory(), small_);
    QCOMPARE(desktop_->currentIndex(), selection);
    QCOMPARE(desktop_->sessionRevision(), session);
    QCOMPARE(desktop_->scrollPosition(), 3.0);
    QCOMPARE(desktop_->tasks(), tasks);
    for (auto i = 0; i < 8; ++i) {
      desktop_->listFolders(fixture_);
      desktop_->listFolders(base + "/克劳德");
    }
    QTRY_VERIFY(!desktop_->folderMenu().value("busy").toBool());
    QCOMPARE(desktop_->folderMenu().value("path").toString(), base + "/克劳德");
    QCOMPARE(desktop_->folderMenu().value("entries").toList().size(), 1);
    QCOMPARE(desktop_->folderMenu().value("entries").toList()[0].toMap()["path"].toString(), texture);
    desktop_->listFolders(fixture_);
    desktop_->closeFolderMenu();
    QTest::qWait(200);
    QVERIFY(desktop_->folderMenu().isEmpty());
    desktop_->listFolders(base + "/不存在");
    QTRY_VERIFY(!desktop_->folderMenu().value("busy").toBool());
    QVERIFY(!desktop_->folderMenu().value("error").toString().isEmpty());
    QVERIFY(desktop_->error().isEmpty());
    QCOMPARE(desktop_->sessionRevision(), session);
    desktop_->listFolders(base);
    desktop_->navigate(texture);
    QTRY_COMPARE(desktop_->directory(), texture);
    QTRY_VERIFY(idle());
    QVERIFY(desktop_->folderMenu().isEmpty());
    QCOMPARE(desktop_->sessionRevision(), session);
    const auto fixtureDrive = QDir::fromNativeSeparators(QFileInfo(root_).absoluteFilePath()).left(3);
    const auto drive = desktop_->breadcrumbs(fixtureDrive + "Model/克劳德/Texture/");
    QCOMPARE(drive.size(), 4);
    QCOMPARE(drive[0].toMap()["path"].toString(), fixtureDrive);
    QCOMPARE(drive[1].toMap()["path"].toString(), fixtureDrive + "Model");
    const auto unc = desktop_->breadcrumbs("\\\\server\\share\\中文\\Texture");
    QCOMPARE(unc.size(), 3);
    QCOMPARE(unc[0].toMap()["path"].toString(), QString("//server/share"));
    QCOMPARE(unc.last().toMap()["path"].toString(), QString("//server/share/中文/Texture"));
    QCOMPARE(desktop_->breadcrumbs("C:/").size(), 1);
    QVERIFY(desktop_->breadcrumbs("").isEmpty());
    desktop_->history(-1);
    QTRY_COMPARE(desktop_->directory(), small_);
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->currentIndex(), selection);
    QCOMPARE(desktop_->selectedCount(), 1);
  }
  void folderNavigationInteraction() {
    QVERIFY(QDir().mkpath(root_ + "/目录导航/Model/克劳德/Texture"));
    QVERIFY(QDir().mkpath(root_ + "/目录导航/Model/场景"));
    QVERIFY(QDir().mkpath(root_ + "/目录导航/Model/道具"));
    window_->resize(1800, 1000);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("conversionVisible", false);
    QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, "assets")));
    workspace->setProperty("focusMode", false);
    desktop_->preference("filesVisible", true);
    desktop_->navigate(root_ + "/目录导航/Model/克劳德/Texture");
    QTRY_COMPARE(desktop_->directory(), root_ + "/目录导航/Model/克劳德/Texture");
    QTRY_VERIFY(idle());
    auto *navigation = item("folderNavigation");
    QVERIFY(navigation);
    const auto findPath = [&](const char *name, const QString &path) -> QQuickItem * {
      for (auto *candidate : visualItems(window_->contentItem(), name))
        if (candidate->property("folderPath").toString() == path) return candidate;
      return nullptr;
    };
    const auto click = [&](QQuickItem *target) {
      QVERIFY(target);
      const auto targetName=target->objectName();
      const auto targetPath=target->property("folderPath").toString();
      const auto before=target->mapToScene(QPointF(target->width()/2,target->height()/2));
      QPointer<QQuickItem> initialTarget=target;
      QSignalSpy readyFrame(window_,&QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!readyFrame.isEmpty());
      QQuickItem *ready=nullptr;
      const auto nameBytes=targetName.toUtf8();
      for(auto *candidate:visualItems(window_->contentItem(),nameBytes.constData()))
        if(candidate->isVisible() && candidate->isEnabled() && candidate->property("folderPath").toString()==targetPath) { ready=candidate; break; }
      QVERIFY(ready);
      const auto position=ready->mapToScene(QPointF(ready->width()/2,ready->height()/2));
      const bool initialDestroyed=initialTarget.isNull();
      QPointer<QQuickItem> readyTarget=ready;
      QTest::mousePress(window_,Qt::LeftButton,Qt::NoModifier,position.toPoint());
      auto *receiver=window_->mouseGrabberItem();
      const auto receiverName=receiver ? receiver->objectName() : QString{};
      while(receiver && receiver!=readyTarget.data()) receiver=receiver->parentItem();
      const bool hitTarget=receiver && readyTarget;
      QTest::mouseRelease(window_,Qt::LeftButton,Qt::NoModifier,position.toPoint());
      auto clicks=evidence_["folder_navigation_clicks"].toArray();
      clicks.append(QJsonObject{{"name",targetName},{"path",targetPath},{"before_x",before.x()},{"before_y",before.y()},{"ready_x",position.x()},{"ready_y",position.y()},{"initial_destroyed",initialDestroyed},{"receiver",receiverName},{"hit_target",hitTarget}});
      evidence_["folder_navigation_clicks"]=clicks;
      QVERIFY(hitTarget);
    };
    const auto model = root_ + "/目录导航/Model";
    const auto session = desktop_->sessionRevision();
    QTest::qWait(100);
    save("folder-before-model-arrow");
    auto *arrow = findPath("breadcrumbChildren", model);
    QTRY_VERIFY((arrow = findPath("breadcrumbChildren", model)));
    QVERIFY(arrow->width() >= 32 && arrow->height() >= 32);
    auto *preview = item("previewPane");
    const auto previewHeight = preview ? preview->height() : 0;
    QElapsedTimer menuClock; menuClock.start();
    click(arrow);
    QTRY_COMPARE(desktop_->folderMenu().value("entries").toList().size(), 3);
    QTRY_VERIFY(!desktop_->folderMenu().value("busy").toBool());
    const auto entriesReadyMs=menuClock.elapsed();
    QCOMPARE(desktop_->sessionRevision(), session);
    if (preview) QCOMPARE(preview->height(), previewHeight);
    auto *sibling = findPath("folderChild", model + "/场景");
    QTRY_VERIFY((sibling = findPath("folderChild", model + "/场景")));
    QCOMPARE(sibling->height(), 36.0);
    const auto delegateReadyMs=menuClock.elapsed();
    QPointer<QQuickItem> initialSibling=sibling;
    const auto positionBeforeLayout=sibling->mapToScene(QPointF(sibling->width()/2,sibling->height()/2));
    QSignalSpy menuFrame(window_,&QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!menuFrame.isEmpty());
    const auto frameReadyMs=menuClock.elapsed();
    // ListView can recycle/recreate an initial delegate during its first layout.
    // Resolve the requested path again after presentation, then click it.
    QTRY_VERIFY((sibling=findPath("folderChild",model + "/场景")));
    const auto positionAfterLayout=sibling->mapToScene(QPointF(sibling->width()/2,sibling->height()/2));
    const auto initialPathAfterFrame=initialSibling ? initialSibling->property("folderPath").toString() : QString("destroyed");
    QTest::mousePress(window_,Qt::LeftButton,Qt::NoModifier,positionAfterLayout.toPoint());
    auto *grabber=window_->mouseGrabberItem();
    while(grabber && grabber->objectName()!="folderChild") grabber=grabber->parentItem();
    const auto hitPath=grabber ? grabber->property("folderPath").toString() : QString{};
    QTest::mouseRelease(window_,Qt::LeftButton,Qt::NoModifier,positionAfterLayout.toPoint());
    evidence_["folder_menu_layout"]=QJsonObject{{"entries_ready_ms",entriesReadyMs},{"delegate_ready_ms",delegateReadyMs},{"frame_ready_ms",frameReadyMs},{"before_x",positionBeforeLayout.x()},{"before_y",positionBeforeLayout.y()},{"after_x",positionAfterLayout.x()},{"after_y",positionAfterLayout.y()},{"pressed_folder",hitPath},{"initial_delegate_after_frame",initialPathAfterFrame}};
    QCOMPARE(hitPath,model + "/场景");
    QTRY_COMPARE(desktop_->directory(), model + "/场景");
    QTRY_VERIFY(idle());
    auto *childrenPopup=navigation->findChild<QObject *>("folderChildrenPopup");
    QVERIFY(childrenPopup);
    QTRY_VERIFY(!childrenPopup->property("visible").toBool());
    QSignalSpy navigationFrame(window_,&QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!navigationFrame.isEmpty());
    auto *name = findPath("breadcrumbName", model);
    QVERIFY(name);
    click(name);
    QTRY_COMPARE(desktop_->directory(), model);
    QTRY_VERIFY(idle());
    auto *back = item("folderBack");
    QVERIFY(back);
    click(back);
    QTRY_COMPARE(desktop_->directory(), model + "/场景");
    QTRY_VERIFY(idle());
    click(item("folderForward"));
    QTRY_COMPARE(desktop_->directory(), model);
    QTRY_VERIFY(idle());
    click(item("folderBack"));
    QTRY_COMPARE(desktop_->directory(), model + "/场景");
    QTRY_VERIFY(idle());
    click(item("folderUp"));
    QTRY_COMPARE(desktop_->directory(), model);
    QTRY_VERIFY(idle());
    click(item("copyFolderPath"));
    QCOMPARE(QGuiApplication::clipboard()->text(), desktop_->directory());
    QMetaObject::invokeMethod(workspace, "openAddress");
    QTRY_VERIFY(item("address") && item("address")->hasActiveFocus());
    auto *address = item("address");
    QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
    QInputMethodEvent commit; commit.setCommitString(small_);
    QCoreApplication::sendEvent(address, &commit);
    QTest::keyClick(window_, Qt::Key_Return);
    QTRY_COMPARE(desktop_->directory(), small_);
    QTRY_VERIFY(idle());
    // Edit/paste an absolute path on a different drive through the same field.
    QTest::keyClick(window_, Qt::Key_L, Qt::ControlModifier);
    QTRY_VERIFY(item("address") && item("address")->hasActiveFocus());
    QGuiApplication::clipboard()->setText("C:/");
    QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
    QTest::keyClick(window_, Qt::Key_V, Qt::ControlModifier);
    QTest::keyClick(window_, Qt::Key_Return);
    QTRY_COMPARE(desktop_->directory(), QString("C:/"));
    QTRY_VERIFY(idle());
    QTest::keyClick(window_, Qt::Key_Left, Qt::AltModifier);
    QTRY_COMPARE(desktop_->directory(), small_);
    QTRY_VERIFY(idle());
    auto longPath = root_ + "/长目录";
    for (auto i = 0; i < 5; ++i) longPath += "/非常长的中文文件夹名称" + QString::number(i);
    QVERIFY(QDir().mkpath(longPath));
    desktop_->navigate(longPath);
    QTRY_COMPARE(desktop_->directory(), longPath);
    QTRY_VERIFY(idle());
    QTRY_VERIFY(item("hiddenAncestors"));
    QVERIFY(item("hiddenAncestors")->width() >= 32);
    QVERIFY(item("hiddenAncestors")->height() >= 32);
    auto *ancestors=navigation->findChild<QObject *>("ancestorMenu");
    QVERIFY(ancestors);
    QCOMPARE(ancestors->property("count").toInt(),0);
    click(item("hiddenAncestors"));
    QTRY_VERIFY(ancestors->property("visible").toBool());
    QTRY_VERIFY(ancestors->property("count").toInt()>0);
    QVERIFY(QMetaObject::invokeMethod(ancestors,"close"));
    QTRY_VERIFY(!ancestors->property("visible").toBool());
    QTRY_COMPARE(ancestors->property("count").toInt(),0);
    QCOMPARE(navigation->height(), 38.0);
    window_->resize(1280, 800);
    QMetaObject::invokeMethod(workspace, "openAddress");
    QTRY_VERIFY(item("address") && item("address")->hasActiveFocus());
    QCOMPARE(item("address")->property("text").toString(), longPath);
    QTest::keyClick(window_, Qt::Key_Home);
    QCOMPARE(item("address")->property("cursorPosition").toInt(), 0);
    QTest::keyClick(window_, Qt::Key_End);
    QCOMPARE(item("address")->property("cursorPosition").toInt(), longPath.size());
    QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
    QTest::keyClick(window_, Qt::Key_C, Qt::ControlModifier);
    QCOMPARE(QGuiApplication::clipboard()->text(), longPath);
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!item("address"));
    QVERIFY(window_->activeFocusItem());
    QTest::keyClick(window_, Qt::Key_Tab);
    QVERIFY(window_->activeFocusItem());
    QTest::keyClick(window_, Qt::Key_Escape);
    auto *drawer = window_->findChild<QObject *>("fileDrawer");
    QVERIFY(drawer);
    QTRY_VERIFY(!drawer->property("visible").toBool());
    window_->resize(1800, 1000);
    desktop_->navigate(small_);
    QTRY_COMPARE(desktop_->directory(), small_);
    QTRY_VERIFY(idle());
    evidence_["folder_navigation"] = "Name/arrow separate clicks; sibling, ancestor, history, clipboard, inline IME path, long-path overflow and narrow keyboard";
  }
  void driveBreadcrumbSelection() {
    QTest::failOnWarning(QRegularExpression(".*DelegateModel::cancel.*"));
    desktop_->navigate(small_); desktop_->filter("",0,0);
    QTRY_COMPARE(desktop_->directory(),small_); QTRY_VERIFY(idle());
    const auto currentRoot = desktop_->breadcrumbs(small_).front().toMap()["path"].toString();
    const auto drives = desktop_->drives();
    QStringList actual, system;
    for (const auto &drive : drives) actual << drive.toMap()["path"].toString();
    for (const auto &drive : QDir::drives()) system << QDir::fromNativeSeparators(drive.absoluteFilePath());
    QCOMPARE(actual,system);
    QVERIFY(actual.contains(currentRoot));
    const auto findPath = [&](const char *name,const QString &path) -> QQuickItem * {
      for(auto *entry:visualItems(window_->contentItem(),name))
        if(entry->property("folderPath").toString()==path) return entry;
      return nullptr;
    };
    const auto click = [&](QQuickItem *target) {
      if(target) QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,target->mapToScene(QPointF(target->width()/2,target->height()/2)).toPoint());
    };
    auto *name=findPath("breadcrumbName",currentRoot);
    QTRY_VERIFY((name=findPath("breadcrumbName",currentRoot)));
    click(name);
    auto *navigation = item("folderNavigation");
    QVERIFY(navigation);
    auto *popup = navigation->findChild<QObject *>("folderDrivesPopup");
    QVERIFY(popup);
    QTRY_VERIFY(popup->property("opened").toBool());
    QCOMPARE(desktop_->directory(),small_);
    QStringList choices;
    for(auto *entry:visualItems(window_->contentItem(),"folderDriveOption"))
      if(entry->isVisible()) choices << entry->property("folderPath").toString();
    QCOMPARE(choices,actual);
    save("drive-breadcrumb-menu");
    QTest::keyClick(window_,Qt::Key_Escape);
    QTRY_VERIFY(!popup->property("visible").toBool());
    auto *arrow=findPath("breadcrumbChildren",currentRoot); QVERIFY(arrow); click(arrow);
    QTRY_VERIFY(popup->property("opened").toBool());
    QVERIFY(desktop_->folderMenu().isEmpty());
    QTest::keyClick(window_,Qt::Key_Escape);
    QTRY_VERIFY(!popup->property("visible").toBool());
    QTRY_VERIFY(arrow->hasActiveFocus());
    for(int repeat=0;repeat<30;++repeat) {
      click(findPath("breadcrumbName",currentRoot));
      QTRY_VERIFY(popup->property("opened").toBool());
      QTest::keyClick(window_,Qt::Key_Escape);
      QTRY_VERIFY(!popup->property("visible").toBool());
    }
    QString missing;
    for(char letter='A'; letter<='Z'; ++letter) {
      const auto candidate=QString(QChar(letter))+":/";
      if(!actual.contains(candidate)) { missing=candidate; break; }
    }
    if(!missing.isEmpty()) {
      desktop_->navigate(missing);
      QTRY_VERIFY(!desktop_->error().isEmpty()); QTRY_VERIFY(idle());
      QCOMPARE(desktop_->directory(),small_);
      desktop_->dismissError();
    }
    QStringList alternatives=actual;
    alternatives.removeAll(currentRoot);
    if(alternatives.isEmpty()) QSKIP("No second system drive is present; menu and unavailable-drive checks completed");
    // Prefer the already accessible temporary-files volume if it differs,
    // without assuming a particular Windows drive letter. Readiness remains
    // an asynchronous navigation result, not a blocking volume probe.
    const auto tempCrumbs=desktop_->breadcrumbs(QDir::tempPath());
    if(!tempCrumbs.isEmpty()) {
      const auto tempRoot=tempCrumbs.front().toMap()["path"].toString();
      if(alternatives.removeAll(tempRoot)) alternatives.prepend(tempRoot);
    }
    QString chosen;
    for(const auto &candidate:alternatives) {
      click(findPath("breadcrumbName",currentRoot));
      QTRY_VERIFY(popup->property("opened").toBool());
      auto *option=findPath("folderDriveOption",candidate);
      if(!option) { QTest::keyClick(window_,Qt::Key_Escape); continue; }
      QTest::qWait(50); // Menu row layout must finish before hit testing.
      click(option);
      QTRY_VERIFY(!popup->property("visible").toBool());
      QTRY_VERIFY(idle());
      if(!desktop_->error().isEmpty()) {
        QCOMPARE(desktop_->directory(),small_);
        desktop_->dismissError();
        continue;
      }
      QCOMPARE(desktop_->directory(),candidate);
      chosen=candidate;
      break;
    }
    if(chosen.isEmpty()) QSKIP("No second enumerated drive is accessible; failure paths kept the original directory");
    evidence_["drive_menu_selected_actual_root"]=chosen;
    desktop_->history(-1); QTRY_COMPARE(desktop_->directory(),small_); QTRY_VERIFY(idle());
  }
  void imageAliasClassification() {
    const auto dir = root_ + "/image-aliases";
    QVERIFY(QDir().mkpath(dir));
    const QStringList extensions{"png", "jpg", "jpeg", "jpe",  "jfif", "bmp",
                                 "dib", "gif", "tif",  "tiff", "tga",  "WEBP",
                                 "ico", "dds", "hdr",  "rgbe", "exr"};
    for (const auto &extension : extensions) {
      QFile file(dir + "/asset." + extension);
      QVERIFY(file.open(QIODevice::WriteOnly));
      file.write("classification fixture only\n");
    }
    desktop_->navigate(dir);
    QTRY_COMPARE(desktop_->directory(), dir);
    QTRY_COMPARE(desktop_->count(), extensions.size());
    QTRY_VERIFY(idle());
    desktop_->filter("", 1, 0);
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->count(), extensions.size());
    for (int i = 0; i < desktop_->count(); ++i)
      QCOMPARE(desktop_->files()->index(i, 0).data(FileList::Kind).toString(),
               QString("image"));
    // Classification is not a decode capability claim.
    desktop_->filter("", 0, 0);
    QTRY_VERIFY(idle());
  }
  void fileViewResetDuringIncubation_data() {
    QTest::addColumn<QString>("viewMode");
    QTest::addColumn<int>("replacementCount");
    QTest::newRow("list-empty") << QString("list") << 0;
    QTest::newRow("list-shrink") << QString("list") << 1;
    QTest::newRow("grid-empty") << QString("thumbnails") << 0;
    QTest::newRow("grid-shrink") << QString("thumbnails") << 1;
    QTest::newRow("tiles-empty") << QString("tiles") << 0;
    QTest::newRow("tiles-shrink") << QString("tiles") << 1;
  }
  void fileViewResetDuringIncubation() {
    QFETCH(QString, viewMode);
    const auto thumbnails = viewMode != "list";
    QFETCH(int, replacementCount);
    QTest::failOnWarning(QRegularExpression(".*DelegateModel::cancel.*"));
    desktop_->navigate(small_);
    QTRY_VERIFY(idle() && desktop_->directory() == small_);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    const auto visible = workspace->isVisible();
    workspace->setVisible(false);
    const auto restoreWorkspace = qScopeGuard([&] { workspace->setVisible(visible); });
    QQmlComponent component(engine_.get());
    component.loadFromModule("FormaView.TestUI", "FilesPane");
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    std::unique_ptr<QObject> object(component.createWithInitialProperties(
        {{"controller", QVariant::fromValue(desktop_.get())}, {"viewMode", viewMode}}));
    auto *pane = qobject_cast<QQuickItem *>(object.get());
    QVERIFY(pane);
    pane->setParentItem(window_->contentItem());
    pane->setSize({320, 600});
    auto *view = pane->findChild<QQuickItem *>(thumbnails ? "fileGrid" : "fileList");
    auto *files = static_cast<FileList *>(desktop_->files());
    QVERIFY(view && view->isVisible());
    files->replace({});
    auto *original = engine_->incubationController();
    QVERIFY(original);
    QTRY_COMPARE(original->incubatingObjectCount(), 0);
    QQmlIncubationController controlled;
    engine_->setIncubationController(&controlled);
    const auto restore = qScopeGuard([&] {
      engine_->setIncubationController(original);
      files->replace({});
      desktop_->navigate(small_);
    });
    const auto entries = [](int count, const QString &prefix) {
      std::vector<FileEntry> rows;
      for (int i = 0; i < count; ++i) {
        const auto name = prefix + QString::number(i) + ".obj";
        rows.push_back({"C:/synthetic/" + name, name, "model"});
      }
      return rows;
    };
    for (int repeat = 0; repeat < 3; ++repeat) {
      files->replace(entries(200, "before-"));
      QTRY_COMPARE(view->property("count").toInt(), 200);
      // Withhold the incubation budget until a cache-buffer delegate is pending.
      QTRY_VERIFY_WITH_TIMEOUT(controlled.incubatingObjectCount() > 0, 5000);
      files->replace(entries(replacementCount, "after-"));
      QTRY_COMPARE(view->property("count").toInt(), replacementCount);
      controlled.incubateFor(100);
      QTRY_COMPARE(controlled.incubatingObjectCount(), 0);
      if (replacementCount) {
        QTRY_VERIFY(view->property("currentItem").value<QQuickItem *>());
        auto *current = view->property("currentItem").value<QQuickItem *>();
        QCOMPARE(current->property("fileName").toString(), QString("after-0.obj"));
      }
    }
  }
  void staleCancellationAndFailure() {
    for (auto i = 0; i < 20; ++i) {
      desktop_->navigate(fixture_);
      desktop_->navigate(small_);
    }
    QTRY_COMPARE_WITH_TIMEOUT(desktop_->directory(), small_, 30000);
    QTRY_COMPARE(desktop_->count(), 1);
    QTRY_VERIFY(idle());
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_COMPARE(desktop_->asset().value("name").toString(),
                 QString("唯一图片.png"));
    const auto session = desktop_->sessionRevision();
    desktop_->openPath(small_ + "/不存在.fbx");
    QTRY_VERIFY(!desktop_->error().isEmpty());
    QCOMPARE(desktop_->sessionRevision(), session);
    QCOMPARE(desktop_->asset().value("name").toString(),
             QString("唯一图片.png"));
    save("02-missing-file");
    desktop_->dismissError();
    desktop_->navigate(fixture_);
    const auto tasks = desktop_->tasks();
    QVERIFY(!tasks.isEmpty());
    desktop_->cancel(tasks.front().toMap()["id"].toString());
    QTRY_VERIFY(idle());
    const auto completed = desktop_->tasks();
    QVERIFY(std::any_of(completed.begin(), completed.end(),
                        [](const QVariant &row) {
                          return row.toMap()["state"] == "cancelled";
                        }));
  }
  void uiImeStateAndLanguages() {
    QVERIFY(QMetaObject::invokeMethod(item("workspace"), "navigate", Q_ARG(QVariant, "assets")));
    desktop_->navigate(fixture_);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
    auto *search = item("search");
    QVERIFY(search);
    search->forceActiveFocus();
    QInputMethodEvent preedit(QString::fromUtf8("图片"), {});
    QCoreApplication::sendEvent(search, &preedit);
    QTest::qWait(200);
    QCOMPARE(desktop_->query(), QString{});
    QTest::keyClick(window_, Qt::Key_Left, Qt::AltModifier);
    QTest::qWait(50);
    QCOMPARE(desktop_->directory(), fixture_);
    QInputMethodEvent commit;
    commit.setCommitString(QString::fromUtf8("图片"));
    QCoreApplication::sendEvent(search, &commit);
    QTRY_COMPARE(desktop_->query(), QString::fromUtf8("图片"));
    QTRY_COMPARE(desktop_->count(), 24);
    desktop_->select(0);
    QTRY_VERIFY(!desktop_->asset().isEmpty());
    QTRY_VERIFY(idle());
    const auto session = desktop_->sessionRevision();
    auto *tasks = item("workspaceTab-tasks");
    QVERIFY(tasks);
    QMetaObject::invokeMethod(tasks, "clicked");
    QTest::qWait(100);
    save("03-tasks");
    QVERIFY(item("workspaceTab-assets"));
    QMetaObject::invokeMethod(item("workspaceTab-assets"), "clicked");
    QCOMPARE(desktop_->sessionRevision(), session);
    desktop_->preference("thumbnails", true);
    QTest::qWait(400);
    save("04-thumbnails");
    for (const auto &language :
         {QString("en"), QString("zh-TW"), QString("zh-CN")}) {
      desktop_->setLanguage(language);
      QTest::qWait(60);
      save("05-" + language);
      QCOMPARE(desktop_->sessionRevision(), session);
    }
    window_->resize(1000, 800);
    QTest::qWait(100);
    save("06-narrow");
    auto *rail = item("fileRail");
    QVERIFY(rail);
    QMetaObject::invokeMethod(rail, "clicked");
    auto *drawer = window_->findChild<QObject *>("fileDrawer");
    QVERIFY(drawer);
    QTRY_VERIFY(drawer->property("opened").toBool());
    QTest::qWait(60);
    save("06b-narrow-files");
    auto popupNumber = 0;
    for (auto *candidate : QGuiApplication::allWindows())
      if (auto *popup = qobject_cast<QQuickWindow *>(candidate);
          popup && popup != window_ && popup->isVisible())
        QVERIFY(captureWindow(popup).save(
            root_ + "/06b-popup-" + QString::number(popupNumber++) + ".png"));
    evidence_["drawer_popup_type"] = drawer->property("popupType").toInt();
    QTest::keyClick(window_, Qt::Key_Escape);
    QVERIFY(drawer->property("opened").toBool());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!drawer->property("opened").toBool());
    QTRY_VERIFY(rail->hasActiveFocus());
    window_->resize(1600, 900);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("focusMode", true);
    QTest::qWait(60);
    save("06c-focus");
    workspace->setProperty("focusMode", false);
    QCOMPARE(desktop_->sessionRevision(), session);
    desktop_->copy("中文路径与只读值");
    QCOMPARE(QGuiApplication::clipboard()->text(), QString("中文路径与只读值"));
    desktop_->preference("thumbnails", false);
    desktop_->filter("", 0, 0);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
  }
  void explainedLossAndErrorText() {
    auto *explain = engine_->singletonInstance<QObject *>("FormaView.TestUI", "Explain");
    QVERIFY(explain);
    const auto table = [&](const char *name) {
      return explain->property(name).value<QJSValue>().toVariant().toMap();
    };
    const auto call = [&](const char *method, const QString &a, const QString &b = {}) {
      QString out;
      if (std::strcmp(method, "lossText") == 0)
        QMetaObject::invokeMethod(explain, method, Q_RETURN_ARG(QString, out), Q_ARG(QString, a), Q_ARG(QString, b));
      else
        QMetaObject::invokeMethod(explain, method, Q_RETURN_ARG(QString, out), Q_ARG(QVariant, a));
      return out;
    };
    const auto hasCjk = [](const QString &s) {
      return std::any_of(s.begin(), s.end(), [](QChar c) { return c.unicode() >= 0x3400 && c.unicode() <= 0x9fff; });
    };
    const auto losses = table("losses");
    QVERIFY(losses.size() >= 50);
    const auto codes = table("errorCodes");
    QCOMPARE(codes.size(), 12);
    for (const auto &[tableName, entries] : {std::pair{"losses", losses}, std::pair{"errorCodes", codes}})
      for (auto it = entries.begin(); it != entries.end(); ++it) {
        const auto row = it.value().toStringList();
        QVERIFY2(row.size() == 3, qPrintable(it.key()));
        QVERIFY2(hasCjk(row[0]) && hasCjk(row[2]), qPrintable(it.key()));
        QVERIFY2(!row[1].isEmpty() && !hasCjk(row[1]), qPrintable(it.key()));
        QVERIFY2(row[0] != row[1] && row[1] != row[2], qPrintable(it.key()));
        // Every explanation says something beyond the technical code itself.
        QVERIFY2(row[1].size() > 12, qPrintable(it.key()));
        Q_UNUSED(tableName);
      }
    for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language);
      QTest::qWait(30);
      QString channel = call("lossText", "omitted_channel", "Source channel omitted: B");
      QVERIFY2(channel.contains("B"), qPrintable(language + channel));
      QVERIFY2(!channel.contains("omitted_channel") && !channel.contains("Source channel omitted:"), qPrintable(channel));
      QCOMPARE(hasCjk(channel), language != "en");
      const auto changed = call("errorText", "input_changed: Input changed after preflight");
      QCOMPARE(hasCjk(changed), language != "en");
      QVERIFY2(!changed.contains("Input changed after preflight"), qPrintable(changed));
      QVERIFY2(call("errorText", "").isEmpty(), "empty stays empty");
      // Unknown messages still get a localized headline; the raw text stays technical.
      const auto unknown = call("errorText", "io: Weird upstream failure 42");
      QCOMPARE(hasCjk(unknown), language != "en");
      QVERIFY2(!unknown.contains("Weird"), qPrintable(unknown));
      const auto fallback = call("errorText", "Something nobody mapped");
      QCOMPARE(hasCjk(fallback), language != "en");
      const auto jpeg = call("lossText", "lossy_codec", "JPEG recompression");
      QCOMPARE(hasCjk(jpeg), language != "en");
      QVERIFY2(jpeg.contains("JPEG"), qPrintable(jpeg));
      // Two-letter service codes (io) must match the bundled headline, and
      // producer details containing replace() patterns must not corrupt text.
      const auto generic = call("errorText", "internal: definitely-unmapped-message-xyz");
      const auto pairing = call("errorText", "invalid_argument: PSK pairing failed: PSA parent records differ; paired evaluation uses the reference PSK hierarchy");
      QVERIFY2(pairing.contains(language == "en" ? "Use reference skeleton" : language == "zh-TW" ? "使用參考模型骨架" : "使用参考模型骨架"), qPrintable(pairing));
      for (const auto *message : {
             "TIFF WhiteIsZero grayscale requires an explicit photometric conversion; convert to BlackIsZero in an image editor before importing",
             "ICC colour model does not match output channels; choose metadata drop or a matching profile",
             "glTF inverse bind matrix cannot be retained by FBX cluster API",
             "Duplicate glTF animation target channel",
             "Invalid glTF sparse animation indices", "Sparse animation value read failed",
             "Animation times must be finite", "Animation key count mismatch", "Non-finite animation value",
             "Cannot open input", "Cannot hold parent directory", "Cannot inspect file handle",
             "Journal already has an owner", "Journal directory contains unrelated entries",
             "Corrupt journal record", "Invalid journal record contract",
             "Journal exceeds 100 preserved temporary records"}) {
        const auto raw = QString("internal: ") + message;
        const auto localized = call("errorText", raw);
        QVERIFY2(localized != generic && !localized.contains(message), qPrintable(raw + " => " + localized));
        QCOMPARE(hasCjk(localized), language != "en");
        QCOMPARE(call("errorTechnical", raw), raw);
      }
      const auto io = call("errorText", "io: Cannot read bounded scope configuration");
      QVERIFY2(io != generic && !io.contains("Cannot read"), qPrintable(io + " | " + generic));
      const auto ambiguous = call("errorText", "out_of_scope: Ambiguous path component rejected");
      const auto nameReason = language == "en" ? QString("trailing space/dot") : language == "zh-TW" ? QString("末尾空格/句點") : QString("末尾空格/句点");
      QVERIFY2(ambiguous.contains(nameReason), qPrintable(ambiguous));
      QVERIFY(ambiguous != call("errorText", "out_of_scope: Only absolute local drive paths are authorized"));
      const auto copied_label = language == "en" ? QStringLiteral("Metadata not copied: ")
                                  : language == "zh-TW" ? QStringLiteral("中繼資料未複製：")
                                                        : QStringLiteral("元数据未复制：");
      QCOMPARE(call("lossText", "metadata_field", "Not copied: key=$&{d}"), copied_label + "key=$&{d}");

      const auto note = call("noteText", "Body: base colour has no usable UV set; source image reference retained without inventing coordinates");
      QCOMPARE(hasCjk(note), language != "en");
      QVERIFY2(note.contains("Body"), qPrintable(note));
      const auto mapping = call("noteText", "Verified mapping: 12/14 bones");
      QCOMPARE(hasCjk(mapping), language != "en");
      QVERIFY2(mapping.contains("12/14"), qPrintable(mapping));
      const auto batch = call("noteText", "Verified mapping: 3/4 bones · 1 of 2 file(s) NOT applied: other.fbx");
      QVERIFY2(batch.contains("3/4") && batch.contains("other.fbx") && !batch.contains("NOT applied") == (language != "en"), qPrintable(batch));
      const auto axes = call("noteText", "FBX · source axes preserved · 0.01 m/unit");
      QCOMPARE(hasCjk(axes), language != "en");
      QVERIFY2(axes.contains("0.01"), qPrintable(axes));
    }
    desktop_->setLanguage("zh-CN");
  }
  void convertOnlyInputsAndFutureFormats() {
    const auto dir = root_ + "/convert-only-list";
    QVERIFY(QDir().mkpath(dir));
    for (const auto *name : {"a.pmx", "b.vrm", "c.abc", "e.fbx", "f.txt"}) {
      QFile file(dir + "/" + name);
      QVERIFY(file.open(QIODevice::WriteOnly));
      file.write("x");
    }
    QImage(8, 8, QImage::Format_RGBA8888).save(dir + "/d.png");
    desktop_->navigate(dir);
    QTRY_COMPARE(desktop_->count(), 5); // pmx, vrm, abc, fbx, png; ABC previews as a geometry cache
    QTRY_VERIFY(idle());
    desktop_->filter("", 2, 0);
    QTRY_COMPARE(desktop_->count(), 3); // models plus conversion-only inputs
    QTRY_VERIFY(idle());
    desktop_->filter("", 4, 0);
    QTRY_COMPARE(desktop_->count(), 1); // the ABC category lists geometry caches only
    QTRY_VERIFY(idle());
    desktop_->filter("", 5, 0);
    QTRY_COMPARE(desktop_->count(), 6);
    QTRY_VERIFY(idle());
    auto *model = desktop_->files();
    int pmx = -1, abc = -1;
    for (int row = 0; row < model->rowCount(); ++row) {
      const auto name = model->index(row, 0).data(FileList::Name).toString();
      if (name == "a.pmx") pmx = row;
      if (name == "c.abc") abc = row;
    }
    QVERIFY(pmx >= 0 && abc >= 0);
    desktop_->select(pmx);
    QTRY_COMPARE(desktop_->asset().value("kind").toString(), QString("convert"));
    QCOMPARE(desktop_->selectedModels(), QStringList{dir + "/a.pmx"});
    desktop_->select(abc);
    QTRY_COMPARE(desktop_->asset().value("name").toString(), QString("c.abc"));
    QCOMPARE(desktop_->asset().value("kind").toString(), QString("cache"));
    // ABC is previewed, never offered as a conversion/export input.
    QVERIFY(desktop_->selectedModels().isEmpty());
#ifdef FORMAVIEW_MODEL_UI
    // A one-byte .abc is not an archive: an explicit error, no preview.
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QTRY_VERIFY_WITH_TIMEOUT(session && !session->busy() && !session->error().isEmpty(), 10000);
    QVERIFY(!session->available());
#endif
    desktop_->clearAsset();
    desktop_->filter("", 0, 0);
    QTRY_VERIFY(idle());
  }
  void abcGeometryCachePreview() {
#if !defined(FORMAVIEW_MODEL_UI) || !defined(FORMAVIEW_TEST_ABC)
    QSKIP("ABC preview requires the model UI and the professional Alembic adapter");
#else
    const auto dir = root_ + "/abc-preview";
    QVERIFY(QDir().mkpath(dir));
    writeAbc(dir + "/fixed.abc", 8, false);
    writeAbc(dir + "/varying.abc", 5, true);
    {
      namespace A = Alembic::Abc;
      namespace G = Alembic::AbcGeom;
      A::OArchive out(Alembic::AbcCoreOgawa::WriteArchive(), (dir + "/curves.abc").toStdString());
      G::OCurves curves(out.getTop(), "hair");
      std::vector<A::V3f> cp{{0, 0, 0}, {0, 1, 0}};
      std::vector<std::int32_t> cv{2};
      curves.getSchema().set(G::OCurvesSchema::Sample(A::P3fArraySample(cp), A::Int32ArraySample(cv)));
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    auto *workspace = item("workspace");
    QVERIFY(session && workspace);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("focusMode", false);
    desktop_->preference("inspectorMode", "auto");
    const auto restore = qScopeGuard([&] {
      desktop_->setLanguage("zh-CN");
      desktop_->clearAsset();
      desktop_->filter("", 0, 0);
    });
    desktop_->navigate(dir);
    QTRY_COMPARE(desktop_->count(), 3);
    QTRY_VERIFY(idle());
    desktop_->filter("", 4, 0);
    QTRY_COMPARE(desktop_->count(), 3);
    QTRY_VERIFY(idle());
    const auto rowOf = [&](const QString &name) {
      for (int row = 0; row < desktop_->files()->rowCount(); ++row)
        if (desktop_->files()->index(row, 0).data(FileList::Name).toString() == name) return row;
      return -1;
    };
    QCOMPARE(desktop_->files()->index(rowOf("fixed.abc"), 0).data(FileList::Kind).toString(), QString("cache"));
    const auto settled = [&](int sample) {
      const auto info = session->cacheInfo();
      return !session->busy() && !session->preparing() && info.value("sample").toInt() == sample &&
             info.value("requested").toInt() == sample && info.value("framed").toBool() && session->frame();
    };
    desktop_->select(rowOf("fixed.abc"));
    QTRY_VERIFY_WITH_TIMEOUT(session->geometryCache() && settled(0), 15000);
    QTRY_VERIFY_WITH_TIMEOUT(modelPanelsReady() && item("modelPane") && item("modelInspector"), 15000);
    QCOMPARE(desktop_->asset().value("kind").toString(), QString("cache"));
    // Timeline replaces the skeletal animation bar; skeleton entry points
    // are hidden or disabled with an explanation.
    QTRY_VERIFY(item("modelCacheTimelineHost"));
    QVERIFY(!item("modelAnimationBarHost"));
    QVERIFY(!item("animExternalAttach"));
    QVERIFY(!item("modelCompareSkeleton"));
    QVERIFY(item("modelModeTab2") && !item("modelModeTab2")->isEnabled());
    QVERIFY(item("cacheSkeletonNote"));
    QVERIFY(item("modelGeometryCache"));
    QTRY_VERIFY(item("cacheMeshReadout"));
    QTRY_COMPARE(item("cacheMeshReadout")->property("label").toString(), QString("/root/sheet"));
    QVERIFY(item("cacheMeshReadout")->property("value").toString().contains(QStringLiteral("固定拓扑")));
    auto *inspector = item("modelInspector");
    inspector->setProperty("tab", 1);
    QTRY_VERIFY(item("modelSkeletonUnavailable"));
    inspector->setProperty("tab", 3);
    QTRY_VERIFY(item("cacheTimelineReadout"));
    // Random jumps: statistics and labels follow the presented sample.
    for (const int target : {6, 2, 7, 0, 4}) {
      session->seekSample(target);
      QTRY_VERIFY_WITH_TIMEOUT(settled(target), 10000);
      const auto info = session->cacheInfo();
      QCOMPARE(info.value("points").toULongLong(), 6ULL);
      QCOMPARE(info.value("faces").toULongLong(), 2ULL);
      QCOMPARE(info.value("corners").toULongLong(), 8ULL);
      QCOMPARE(session->documentSnapshot()->meshes.at(0).uvs.at(0).at(0).x(), static_cast<double>(target));
      QTRY_VERIFY(item("cacheTime")->property("text").toString().contains(QString("%1 / 7").arg(target)));
      QVERIFY(item("cacheStatistics")->property("text").toString().contains(QStringLiteral("点 6 · 面 2 · 角 8")));
      QVERIFY(item("cacheTimelineReadout")->property("value").toString().startsWith(QString("8 / %1").arg(target)));
    }
    // The sample field and the step buttons drive the same random access.
    auto *field = item("cacheSampleInput");
    QVERIFY(field);
    field->setProperty("text", "5");
    QMetaObject::invokeMethod(field, "editingFinished");
    QTRY_VERIFY_WITH_TIMEOUT(settled(5), 10000);
    QMetaObject::invokeMethod(item("cacheStepForward"), "clicked");
    QTRY_VERIFY_WITH_TIMEOUT(settled(6), 10000);
    // Playback through the timeline button reaches the last sample.
    session->setLoop(false);
    session->seekSample(0);
    QTRY_VERIFY_WITH_TIMEOUT(settled(0), 10000);
    QMetaObject::invokeMethod(item("cachePlay"), "clicked");
    QTRY_VERIFY(session->playing());
    QTRY_VERIFY_WITH_TIMEOUT(!session->playing() && settled(7), 15000);
    session->setLoop(true);
    // Three languages.
    desktop_->setLanguage("en");
    QTRY_VERIFY(item("cacheTime")->property("text").toString().startsWith("sample 7 / 7"));
    QVERIFY(item("cacheStatistics")->property("text").toString().contains("points 6 · faces 2 · corners 8"));
    desktop_->setLanguage("zh-TW");
    QTRY_VERIFY(item("cacheTime")->property("text").toString().startsWith(QStringLiteral("取樣 7 / 7")));
    desktop_->setLanguage("zh-CN");
    // Switching files while a sample read is in flight discards the old one.
    session->seekSample(3);
    desktop_->select(rowOf("varying.abc"));
    QTRY_VERIFY_WITH_TIMEOUT(session->path().endsWith("varying.abc") && settled(0), 15000);
    QTest::qWait(100);
    QVERIFY(session->documentSnapshot()->geometryCache->path().endsWith("varying.abc"));
    QCOMPARE(session->cacheInfo().value("samples").toInt(), 5);
    for (const int target : {4, 1, 3}) {
      session->seekSample(target);
      QTRY_VERIFY_WITH_TIMEOUT(settled(target), 10000);
      QCOMPARE(session->cacheInfo().value("points").toULongLong(), static_cast<qulonglong>(2 * (target + 2)));
      QCOMPARE(session->cacheInfo().value("faces").toULongLong(), static_cast<qulonglong>(target + 1));
    }
    QTRY_VERIFY(item("cacheMeshReadout"));
    QTRY_VERIFY(item("cacheMeshReadout")->property("value").toString().contains(QStringLiteral("变化拓扑")));
    // Unsupported variants are explained, not shown as success.
    desktop_->select(rowOf("curves.abc"));
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && !session->error().isEmpty(), 15000);
    QVERIFY(!session->available());
    QTRY_VERIFY(item("modelErrorExplained"));
    QVERIFY(item("modelErrorExplained")->property("explanation").toString().contains(QStringLiteral("多边形网格")));
    evidence_["abc_preview"] = QJsonObject{{"fixed_samples", 8}, {"varying_samples", 5},
        {"render_mode", "offscreen software; workflow assertions only"}};
#endif
  }
  void abcCurrentFrameExport() {
#if !defined(FORMAVIEW_MODEL_UI) || !defined(FORMAVIEW_TEST_ABC) || !defined(FORMAVIEW_IMAGE_UI) || !defined(FORMAVIEW_MODEL_EXPORT)
    QSKIP("ABC frame export requires the model UI, image jobs and the FBX writer");
#else
    const auto dir = root_ + "/abc-frame-export";
    QVERIFY(QDir().mkpath(dir + "/out"));
    writeAbc(dir + "/fixed.abc", 8, false);
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace");
    QVERIFY(session && service && workspace);
    const auto findWindow = []() -> QQuickWindow * {
      for (auto *candidate : QGuiApplication::topLevelWindows())
        if (candidate->objectName() == "quickExportWindow" && candidate->isVisible())
          return qobject_cast<QQuickWindow *>(candidate);
      return nullptr;
    };
    const auto cleanup = qScopeGuard([&] {
      if (auto *w = findWindow()) w->close();
      desktop_->setLanguage("zh-CN");
      desktop_->clearAsset();
    });
    const auto settled = [&](int sample) {
      const auto info = session->cacheInfo();
      return !session->busy() && !session->preparing() && info.value("sample").toInt() == sample &&
             info.value("requested").toInt() == sample && info.value("framed").toBool();
    };
    desktop_->openPath(dir + "/fixed.abc");
    QTRY_VERIFY_WITH_TIMEOUT(session->geometryCache() && settled(0), 15000);
    session->seekSample(3);
    QTRY_VERIFY_WITH_TIMEOUT(settled(3), 10000);
    auto *menu = window_->findChild<QObject *>("previewActionsMenu");
    auto *shortcut = window_->findChild<QObject *>("quickAbcFrameExport");
    QVERIFY(menu && shortcut);
    // Effective item visibility needs the menu open.
    QVERIFY(QMetaObject::invokeMethod(menu, "open"));
    QTRY_VERIFY(shortcut->property("visible").toBool() && shortcut->property("enabled").toBool());
    QVERIFY(!window_->findChild<QObject *>("quickModelExport")->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(menu, "close"));
    QVERIFY(QMetaObject::invokeMethod(shortcut, "triggered"));
    QTRY_VERIFY(findWindow());
    auto *quick = findWindow();
    QCOMPARE(quick->property("abcSample").toInt(), 3);
    const auto expectedSeconds = session->cacheInfo().value("time").toDouble();
    QCOMPARE(quick->property("abcSeconds").toDouble(), expectedSeconds);
    // The export keeps the frame bound at open time.
    session->seekSample(5);
    QTRY_VERIFY_WITH_TIMEOUT(settled(5), 10000);
    QCOMPARE(quick->property("abcSample").toInt(), 3);
    const auto field = [&](const char *name) { return quick->findChild<QQuickItem *>(name); };
    auto *content = field("modelExportContent");
    QVERIFY(content && content->property("currentIndex").toInt() == 1 && !content->isEnabled());
    QTRY_VERIFY(field("modelExportAbcFrame") &&
                field("modelExportAbcFrame")->property("value").toString().startsWith(QStringLiteral("采样 3 · ")));
    auto *outputRoot = field("conversionOutputRoot");
    QVERIFY(outputRoot && outputRoot->setProperty("text", dir + "/out"));
    QVERIFY(QMetaObject::invokeMethod(outputRoot, "textEdited"));
    auto *create = field("createImagePlan");
    QVERIFY(create && create->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(create, "clicked"));
    // Frame exports declare losses, so the window stops at review.
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready" &&
                                 quick->property("phase").toString() == "preflight", 20000);
    const auto items = service->plan().value("items").toList();
    QCOMPARE(items.size(), 1);
    const auto request = items.front().toMap().value("request").toMap();
    QCOMPARE(request.value("options").toMap().value("abc_sample").toInt(), 3);
    QVERIFY(request.value("output").toString().contains("frame3"));
    QStringList codes;
    for (const auto &loss : items.front().toMap().value("preflight").toMap().value("losses").toList())
      codes << loss.toMap().value("code").toString();
    QVERIFY2(codes.contains("abc_single_sample") && codes.contains("abc_transforms_baked"), qPrintable(codes.join(",")));
    auto *submit = field("submitImagePlan");
    auto *ack = field("acknowledgeImageLosses");
    QVERIFY(submit && ack && !submit->isEnabled());
    ack->setProperty("checked", true);
    QTRY_VERIFY(submit->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(submit, "clicked"));
    QTRY_VERIFY_WITH_TIMEOUT(quick->property("phase") == "job", 20000);
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 30000);
    const auto exported = service->job().value("items").toList().front().toMap().value("result").toMap()
                              .value("committed_output").toString();
    QVERIFY2(QFileInfo::exists(exported) && exported.endsWith(".fbx") && exported.contains("frame3"), qPrintable(exported));
    evidence_["abc_frame_export"] = QJsonObject{{"output", exported}, {"losses", QJsonArray::fromStringList(codes)}};
#endif
  }
  void viewHistoryAndResourceRecovery() {
    desktop_->navigate(fixture_);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
    desktop_->filter("asset", 2, 0);
    QTRY_COMPARE(desktop_->count(), 10000);
    QTRY_VERIFY(idle());
    desktop_->select(5);
    QTRY_VERIFY(idle());
    desktop_->saveView(12);
    desktop_->navigate(small_);
    QTRY_COMPARE(desktop_->count(), 1);
    QTRY_VERIFY(idle());
    desktop_->history(-1);
    QTRY_COMPARE(desktop_->count(), 10000);
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->query(), QString("asset"));
    QCOMPARE(desktop_->typeFilter(), 2);
    QCOMPARE(desktop_->currentIndex(), 5);
    QCOMPARE(desktop_->scrollPosition(), 12.0);
    auto *list = item("fileList");
    QVERIFY(list);
    QTRY_VERIFY(std::abs(list->property("contentY").toDouble() - 720) < 2);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    const auto session = desktop_->sessionRevision();
    QMetaObject::invokeMethod(workspace, "toggleFiles");
    QTest::qWait(30);
    QMetaObject::invokeMethod(workspace, "toggleFiles");
    QTest::qWait(60);
    QCOMPARE(desktop_->sessionRevision(), session);
    QTRY_VERIFY(std::abs(list->property("contentY").toDouble() - 720) < 2);
    desktop_->preference("thumbnails", true);
    QTest::qWait(60);
    auto *grid = item("fileGrid");
    QVERIFY(grid);
    const auto columns = std::max(1, static_cast<int>(grid->width() / 128));
    QTRY_VERIFY(std::abs(grid->property("contentY").toDouble() -
                        12.0 / columns * 116) < 2);
    desktop_->preference("thumbnails", false);
    QTest::qWait(60);
    QVERIFY(
        !desktop_->reportMissingResource(session - 1, "stale", "missing.png"));
    QVERIFY(desktop_->reportMissingResource(session, "diffuse",
                                            fixture_ + "/missing.png"));
    desktop_->applyResource("diffuse");
    QCOMPARE(desktop_->resourceIssues().front().toMap()["state"].toString(),
             QString("missing"));
    desktop_->validateResource("diffuse", fixture_ + "/missing.png");
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->resourceIssues().front().toMap()["state"].toString(),
             QString("missing"));
    desktop_->validateResource("diffuse", small_ + "/唯一图片.png");
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->resourceIssues().front().toMap()["state"].toString(),
             QString("checked"));
    save("07-resource-candidate");
    desktop_->applyResource("diffuse");
    QCOMPARE(desktop_->resourceIssues().front().toMap()["state"].toString(),
             QString("mapped"));
    QCOMPARE(desktop_->sessionRevision(), session);
    desktop_->clearAsset();
    QVERIFY(desktop_->resourceIssues().isEmpty());
    desktop_->filter("", 0, 0);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
  }
  void keyboardMouseDropAndReadOnly() {
    QVERIFY(QMetaObject::invokeMethod(item("workspace"), "navigate", Q_ARG(QVariant, "assets")));
    window_->requestActivate();
    QTRY_VERIFY(window_->isActive());
    desktop_->navigate(fixture_);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
    auto *list = item("fileList");
    QVERIFY(list);
    list->setProperty("contentY", 0);
    QTest::qWait(60);
    desktop_->select(0);
    QTRY_VERIFY(idle());
    const auto session = desktop_->sessionRevision();
    QQuickItem *target = nullptr;
    for (auto *child : visualItems(window_->contentItem(), "fileDelegate"))
      if (child->isVisible() && child->property("index").toInt() == 2) {
        target = child;
        break;
      }
    QVERIFY(target);
    QTest::mouseClick(window_, Qt::LeftButton, Qt::ControlModifier,
                      target->mapToScene(QPointF(30, 15)).toPoint());
    QCOMPARE(desktop_->selectedCount(), 2);
    QCOMPARE(desktop_->sessionRevision(), session);
    auto *inspector = item("inspectorPane");
    QVERIFY(inspector);
    const auto previousTab = inspector->property("showInfo");
    const auto restoreTab = qScopeGuard([&] { inspector->setProperty("showInfo", previousTab); });
    inspector->setProperty("showInfo", true);
    QQuickItem *value = nullptr;
    for (auto *child : visualItems(window_->contentItem(), "readoutValue"))
      if (child->isVisible() &&
          child->property("text") == desktop_->asset()["path"]) {
        value = child;
        break;
      }
    QVERIFY(value);
    const auto text = value->property("text").toString();
    value->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_9);
    QCOMPARE(value->property("text").toString(), text);
    QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
    QTest::keyClick(window_, Qt::Key_C, Qt::ControlModifier);
    QCOMPARE(QGuiApplication::clipboard()->text(), text);
    auto *filterButton = item("filterButton");
    QVERIFY(filterButton);
    QMetaObject::invokeMethod(filterButton, "clicked");
    QTest::qWait(40);
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(filterButton->hasActiveFocus());
    QTest::keyClick(window_, Qt::Key_L, Qt::ControlModifier);
    auto *address = item("address");
    QTRY_VERIFY((address = item("address")));
    QTRY_VERIFY(address->hasActiveFocus());
    QTest::keyClick(window_, Qt::Key_Escape);
    QMimeData mime;
    mime.setUrls({QUrl::fromLocalFile(small_ + "/唯一图片.png")});
    QDragEnterEvent enter(QPointF(600, 400), Qt::CopyAction, &mime,
                          Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(window_, &enter);
    QVERIFY(enter.isAccepted());
    QDropEvent drop(QPointF(600, 400), Qt::CopyAction, &mime, Qt::LeftButton,
                    Qt::NoModifier);
    QCoreApplication::sendEvent(window_, &drop);
    QVERIFY(drop.isAccepted());
    QTRY_COMPARE(desktop_->directory(), small_);
    QTRY_COMPARE(desktop_->count(), 1);
    QTRY_VERIFY(idle());
    // The location field is only populated while editing (folder navigation
    // plan 2 shows breadcrumbs otherwise): opening it must show the new folder.
    QTest::keyClick(window_, Qt::Key_L, Qt::ControlModifier);
    QTRY_VERIFY((address = item("address")) && address->isVisible() && address->hasActiveFocus());
    QCOMPARE(address->property("text").toString(), small_);
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!item("address") || !item("address")->isVisible());
    desktop_->navigate(fixture_);
    desktop_->filter("", 0, 0);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
  }
  void gridDirectionalNavigation() {
    desktop_->navigate(fixture_);
    desktop_->filter("", 0, 0);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
    desktop_->preference("thumbnails", true);
    QTest::qWait(60);
    auto *grid = item("fileGrid");
    QVERIFY(grid);
    desktop_->select(0);
    QTRY_VERIFY(idle());
    grid->forceActiveFocus();
    const auto session = desktop_->sessionRevision();
    QTest::keyClick(window_, Qt::Key_Right, Qt::ControlModifier);
    QCOMPARE(desktop_->currentIndex(), 1);
    QCOMPARE(desktop_->selectedCount(), 2);
    QCOMPARE(desktop_->sessionRevision(), session);
    QTest::keyClick(window_, Qt::Key_Right, Qt::ShiftModifier);
    QCOMPARE(desktop_->currentIndex(), 2);
    QCOMPARE(desktop_->selectedCount(), 2);
    QTest::keyClick(window_, Qt::Key_Left,
                    Qt::ControlModifier | Qt::ShiftModifier);
    QCOMPARE(desktop_->currentIndex(), 1);
    QCOMPARE(desktop_->selectedCount(), 2);
    const auto columns = std::max(1, static_cast<int>(grid->width() / 128));
    QTest::keyClick(window_, Qt::Key_Down);
    QCOMPARE(desktop_->currentIndex(), 1 + columns);
    QTest::keyClick(window_, Qt::Key_Up);
    QCOMPARE(desktop_->currentIndex(), 1);
    QTest::keyClick(window_, Qt::Key_Left);
    QCOMPARE(desktop_->currentIndex(), 0);
    QTRY_VERIFY(idle());
    const auto firstSession = desktop_->sessionRevision();
    QTest::keyClick(window_, Qt::Key_Left);
    QTest::keyClick(window_, Qt::Key_Up);
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->currentIndex(), 0);
    QCOMPARE(desktop_->sessionRevision(), firstSession);
    QTest::keyClick(window_, Qt::Key_End);
    QTRY_VERIFY(idle());
    const auto lastSession = desktop_->sessionRevision();
    QTest::keyClick(window_, Qt::Key_Right);
    QTest::keyClick(window_, Qt::Key_Down);
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->currentIndex(), desktop_->count() - 1);
    QCOMPARE(desktop_->sessionRevision(), lastSession);
    desktop_->preference("thumbnails", false);
    QTest::qWait(60);
    desktop_->select(0);
    QTRY_VERIFY(idle());
    auto *list = item("fileList");
    QVERIFY(list);
    list->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Right);
    QCOMPARE(desktop_->currentIndex(), 0);
    QTest::keyClick(window_, Qt::Key_Down);
    QCOMPARE(desktop_->currentIndex(), 1);
    QTRY_VERIFY(idle());
  }
  void windowCaptureLifecycle() {
    QQuickWindow probe;
    const auto retire=qScopeGuard([&]{probe.hide();probe.releaseResources();});
    probe.resize(320,240);
    QSignalSpy swaps(&probe,&QQuickWindow::frameSwapped);
    probe.show();
    QVERIFY(QTest::qWaitForWindowExposed(&probe));
    QTRY_VERIFY(swaps.count()>0);
    QVERIFY(!captureExposedWindow(&probe).isNull());
    probe.hide();
    QVERIFY(captureExposedWindow(&probe).isNull());
    probe.show();
    QVERIFY(QTest::qWaitForWindowExposed(&probe));
    probe.showMinimized();
    QTRY_COMPARE(probe.visibility(),QWindow::Minimized);
    QVERIFY(captureExposedWindow(&probe).isNull());
    probe.showNormal();
    QVERIFY(QTest::qWaitForWindowExposed(&probe));
    QVERIFY(probe.close());
    QVERIFY(!probe.handle());
    QVERIFY(captureExposedWindow(&probe).isNull());
    QVERIFY(!probe.handle()); // Guard must not recreate the native window.
    probe.create();
    QVERIFY(captureExposedWindow(&probe).isNull());
    const auto before=swaps.count();
    probe.show();
    QVERIFY(QTest::qWaitForWindowExposed(&probe));
    QTRY_VERIFY(swaps.count()>before);
    QVERIFY(!captureExposedWindow(&probe).isNull());
  }
  void explorerAssociationReuse() {
#ifdef Q_OS_WIN
    QTemporaryDir run(root_ + "/explorer-XXXXXX");
    QVERIFY(run.isValid());
    QSettings profile(run.filePath("settings/FormaView/FormaView.ini"), QSettings::IniFormat);
    const auto exe = QCoreApplication::applicationDirPath() + "/formaview.exe";
    std::vector<std::unique_ptr<QProcess>> launched;
    const auto cleanup = qScopeGuard([&] {
      for (const auto &p : launched) if (p->state() != QProcess::NotRunning) {
        p->terminate();
        if (!p->waitForFinished(3000)) { p->kill(); p->waitForFinished(); }
      }
    });
    const auto launch = [&](const QString &path) -> QProcess * {
      auto &p = launched.emplace_back(std::make_unique<QProcess>());
      p->start(exe, {"--trace", run.filePath(QString::number(launched.size()) + ".json"), "--open", path});
      return p.get();
    };
    const auto hwndFor = [](QProcess *p) {
      struct Find { DWORD pid; HWND window{}; } find{static_cast<DWORD>(p->processId())};
      EnumWindows([](HWND w, LPARAM data) -> BOOL {
        auto &f = *reinterpret_cast<Find *>(data);
        DWORD id{}; GetWindowThreadProcessId(w, &id);
        if (f.pid == id && IsWindowVisible(w) && !GetWindow(w, GW_OWNER)) { f.window = w; return FALSE; }
        return TRUE;
      }, reinterpret_cast<LPARAM>(&find));
      return find.window;
    };
    const auto opened = [&](const QString &path) {
      profile.sync();
      return profile.value("recent").toStringList().value(0) == QFileInfo(path).absolutePath();
    };
    QStringList images;
    for (int i = 0; i < 5; ++i) {
      const auto dir = run.filePath("中文 素材 " + QString::number(i));
      QVERIFY(QDir().mkpath(dir));
      images << dir + "/色 卡.png";
      QVERIFY(QFile::copy(small_ + "/唯一图片.png", images.last()));
    }
    auto *first = launch(images[0]);
    QVERIFY(first->waitForStarted());
    auto *second = launch(images[1]);
    QVERIFY(second->waitForStarted());
    QTRY_VERIFY_WITH_TIMEOUT((first->state() == QProcess::NotRunning) != (second->state() == QProcess::NotRunning), 20000);
    auto *owner = first->state() != QProcess::NotRunning ? first : second;
    QTRY_VERIFY(hwndFor(owner));
    const auto mainWindow = hwndFor(owner);
    ShowWindow(mainWindow, SW_MINIMIZE);
    auto *reuse = launch(images[2]);
    QVERIFY(reuse->waitForFinished(15000));
    QCOMPARE(reuse->exitCode(), 0);
    QTRY_VERIFY(opened(images[2]));
    QTRY_VERIFY(!IsIconic(mainWindow));
    const auto model = run.filePath("独立 模型.obj");
    QFile obj(model); QVERIFY(obj.open(QIODevice::WriteOnly));
    obj.write("v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n"); obj.close();
    auto *modelOwner = launch(model);
    QTRY_VERIFY_WITH_TIMEOUT(hwndFor(modelOwner), 15000);
    profile.setValue("explorer/reuseImageWindow", false);
    profile.setValue("explorer/reuseModelWindow", true);
    profile.sync();
    ShowWindow(mainWindow, SW_MINIMIZE);
    auto *extra = launch(images[3]);
    QTRY_VERIFY_WITH_TIMEOUT(hwndFor(extra), 15000);
    QTRY_VERIFY(opened(images[3]));
    auto *sameModel = launch(model);
    QVERIFY(sameModel->waitForFinished(15000));
    QCOMPARE(sameModel->exitCode(), 0);
    profile.setValue("explorer/reuseImageWindow", true);
    profile.setValue("explorer/reuseModelWindow", false);
    profile.sync();
    const auto otherModel = run.filePath("other-model/second.obj");
    QVERIFY(QDir().mkpath(QFileInfo(otherModel).absolutePath()));
    QVERIFY(QFile::copy(model, otherModel));
    auto *extraModel = launch(otherModel);
    QTRY_VERIFY_WITH_TIMEOUT(hwndFor(extraModel), 15000);
    // Wait for this window's scan before using the shared recent-folder
    // record to verify the last Explorer request.
    QTRY_VERIFY(opened(otherModel));
    // The older image window stayed minimized while the newer image and model opened.
    // Minimize the newer image too, then observe which one Explorer restores.
    QVERIFY(IsIconic(mainWindow));
    ShowWindow(hwndFor(extra), SW_MINIMIZE);
    QTRY_VERIFY(IsIconic(hwndFor(extra)));
    auto *last = launch(images[4]);
    QVERIFY(last->waitForFinished(15000));
    QTRY_VERIFY(opened(images[4]));
    QTRY_VERIFY(!IsIconic(hwndFor(extra)));
    QVERIFY(IsIconic(mainWindow));
#else
    QSKIP("Windows Explorer association");
#endif
  }
  void directionCameraStability_data() {
    QTest::addColumn<bool>("animated");
    QTest::addColumn<bool>("manual");
    QTest::addColumn<bool>("external");
    QTest::newRow("static-fit") << false << false << false;
    QTest::newRow("static-manual") << false << true << false;
    QTest::newRow("playing-fit") << true << false << false;
    QTest::newRow("playing-manual") << true << true << false;
    if (!qEnvironmentVariableIsEmpty("FORMAVIEW_MODEL_PREVIEW_SAMPLE"))
      QTest::newRow("original-model-manual") << false << true << true;
  }
  void directionCameraStability() {
#ifdef FORMAVIEW_MODEL_UI
    QFETCH(bool, animated);
    QFETCH(bool, manual);
    QFETCH(bool, external);
    const auto fixture = QFINDTESTDATA("fixtures/direction-plane.gltf");
    QVERIFY(!fixture.isEmpty());
    QString path = external ? qEnvironmentVariable("FORMAVIEW_MODEL_PREVIEW_SAMPLE") : fixture;
    if (!animated && !external) {
      QFile source(fixture);
      QVERIFY(source.open(QIODevice::ReadOnly));
      auto data = QJsonDocument::fromJson(source.readAll()).object();
      data.remove("animations");
      path = root_ + "/static-directions.gltf";
      QFile output(path);
      QVERIFY(output.open(QIODevice::WriteOnly));
      QVERIFY(output.write(QJsonDocument(data).toJson()) > 0);
    }
    desktop_->clearAsset();
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    desktop_->openPath(path);
    QTRY_VERIFY(modelPanelsReady() && session->available() && !session->busy() && !session->preparing());
    auto *view = window_->findChild<ModelView *>("modelViewport");
    QVERIFY(view);
    QTRY_VERIFY(view->frame && view->height() > 10 && view->width() > 10);
    if (animated) {
      session->seek(.45);
      QTRY_VERIFY(view->frame && std::abs(view->frame->seconds - .45) < .01);
    }
    QVERIFY(view->cameraState().value("automatic").toBool());
    if (manual) {
      view->orbit(35, -17);
      view->panBy(45, 22);
      view->zoomBy(1.65);
    }
    QTest::qWait(100);
    const auto camera = view->cameraState();
    const auto matrix = view->viewMatrix;
    const auto rect = view->mapRectToScene(view->boundingRect());
    struct Probe { bool matrixChanged{}, rectChanged{}; std::atomic<int> swaps{}, badMatrix{}, badRect{}; };
    const auto probe = std::make_shared<Probe>();
    const auto synced = connect(window_, &QQuickWindow::afterSynchronizing, window_, [=] {
      // GUI is blocked here. Sample the same matrix the renderer synchronized.
      probe->matrixChanged = view->viewMatrix != matrix;
      probe->rectChanged = view->mapRectToScene(view->boundingRect()) != rect;
    }, Qt::DirectConnection);
    const auto swapped = connect(window_, &QQuickWindow::frameSwapped, window_, [probe] {
      ++probe->swaps;
      if (probe->matrixChanged) ++probe->badMatrix;
      if (probe->rectChanged) ++probe->badRect;
    }, Qt::DirectConnection);
    const auto cleanup = qScopeGuard([&] {
      disconnect(synced); disconnect(swapped);
      if (session->playing()) session->togglePlay();
    });
    if (animated) { session->togglePlay(); QVERIFY(session->playing()); }
    for (int mask : {1,3,2,0,2,3,1,0}) {
      const int bit = session->directionMask() ^ mask;
      auto *button = item(bit == 1 ? "modelNormals" : "modelTangents");
      QVERIFY(button && button->width() > 0);
      const int before = probe->swaps.load();
      QTest::mouseClick(window_, Qt::LeftButton, {}, button->mapToScene(button->boundingRect().center()).toPoint());
      QTRY_COMPARE(session->directionMask(), mask);
      QTRY_VERIFY(view->frame && view->frame->normalDirections == bool(mask & 1) &&
                  (view->frame->sourceTangents || view->frame->uvTangents) == bool(mask & 2));
      window_->update();
      QTRY_VERIFY(probe->swaps.load() > before);
    }
    qInfo() << "swapped frames" << probe->swaps.load() << "changed projection" << probe->badMatrix.load()
            << "changed viewport" << probe->badRect.load();
    QCOMPARE(probe->badRect.load(), 0);
    QCOMPARE(probe->badMatrix.load(), 0);
    QCOMPARE(view->cameraState(), camera);
    if (external) save("original-model-camera-after-toggles");
    if (animated) session->togglePlay();
    disconnect(synced); disconnect(swapped);
    view->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_F);
    QVERIFY(view->cameraState().value("selected").toBool());
    QTest::keyClick(window_, Qt::Key_Home);
    QVERIFY(view->cameraState().value("automatic").toBool());
    QVERIFY(!view->cameraState().value("selected").toBool());
#else
    QSKIP("Model workspace required");
#endif
  }
  void meshDirectionGuides() {
#ifdef FORMAVIEW_MODEL_UI
    ModelSession session;
    const auto path = QFINDTESTDATA("fixtures/direction-plane.gltf");
    QVERIFY(!path.isEmpty());
    session.open(path);
    QTRY_VERIFY_WITH_TIMEOUT(session.available() && session.frame(), 10000);
    QCOMPARE(session.directionMask(), 0);
    QCOMPARE(session.frame()->directionVertices, 0U);
    session.setDirectionMask(1);
    QTRY_COMPARE(session.frame()->directionVertices, 18U);
    session.setDirectionMask(2);
    QTRY_COMPARE(session.frame()->directionVertices, 12U);
    session.setDirectionMask(3);
    QTRY_COMPARE(session.frame()->directionVertices, 30U);
    QCOMPARE(session.tangentSource(), QString("mixed"));
    const auto delta = [&](int line) {
      const auto f = session.frame();
      const auto first = f->guides.size() - f->selectionVertices - f->directionVertices + 2 * line;
      const auto &a = f->guides.at(first), &b = f->guides.at(first + 1);
      return QVector3D(b.x - a.x, b.y - a.y, b.z - a.z).normalized();
    };
    const auto f = session.frame();
    const auto base = f->guides.size() - f->selectionVertices - f->directionVertices;
    const auto &firstCorner = f->guides[base], &hardCorner = f->guides[base + 12];
    QCOMPARE(QVector3D(firstCorner.x, firstCorner.y, firstCorner.z),
             QVector3D(hardCorner.x, hardCorner.y, hardCorner.z));
    const auto basis = session.documentSnapshot()->displayBasis;
    const auto check = [&](int line, QVector3D expected) {
      return QVector3D::dotProduct(delta(line), basis.mapVector(expected).normalized()) > .995F;
    };
    QVERIFY(check(0, {0,0,1}));
    QVERIFY(check(1, {0,1,0})); // Authored T overrides UV-derived +X.
    QVERIFY(check(6, {0,1,0})); // Hard edge at the same origin.
    QVERIFY(check(7, {-1,0,0})); // Mirrored U on second triangle.
    session.seek(1);
    QTRY_VERIFY(check(1, {-1,0,0}));
    QVERIFY(check(7, {0,-1,0}));
    auto dense = *session.documentSnapshot();
    auto &indices = dense.meshes.front().triangles;
    const auto triangle = indices;
    for (int copy = 1; copy < 4096; ++copy)
      indices.insert(indices.end(), triangle.begin(), triangle.end());
    const auto bounded = buildModelFrames(dense, session.renderStateForTest(), 1, {}).model;
    QVERIFY(bounded->sourceTriangles >= 4096);
    QVERIFY(bounded->directionVertices > 0 && bounded->directionVertices <= 512 * 12);
    session.setDirectionMask(0);
    QTRY_COMPARE(session.frame()->directionVertices, 0U);

    auto *live = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(live);
    desktop_->openPath(path);
    QTRY_VERIFY(modelPanelsReady() && live->path() == path && live->available() &&
                !live->busy() && !live->preparing());
    QTRY_VERIFY(item("modelNormals") && item("modelTangents"));
    QCOMPARE(live->directionMask(), 0);
    for (const auto *name : {"modelNormals", "modelTangents"}) {
      auto *control = item(name);
      QTRY_VERIFY(control->isEnabled() && control->width() > 0 && control->height() > 0);
      const auto center = control->mapToScene(control->boundingRect().center());
      QTest::mouseClick(window_, Qt::LeftButton, {}, center.toPoint());
      if (!control->property("checked").toBool()) {
        save("direction-click-" + QString::fromLatin1(name));
        qInfo() << name << center << control->size() << window_->size() << live->directionMask();
      }
      QTRY_VERIFY2(control->property("checked").toBool(), name);
    }
    QTRY_VERIFY(live->frame() && live->frame()->directionVertices == 30);
    ModelView *viewport{};
    QTRY_VERIFY((viewport = window_->findChild<ModelView *>("modelViewport")));
    QTRY_VERIFY(viewport->frame == live->frame());
    save("model-normal-tangent-directions");
#else
    QSKIP("Model workspace required");
#endif
  }
  void nativeFrameAppearance() {
#if defined(Q_OS_WIN) && defined(FORMAVIEW_IMAGE_UI)
    const auto previousAppearance = desktop_->preferences().value("appearance", "light");
    const auto restoreAppearance = qScopeGuard([&] { desktop_->preference("appearance", previousAppearance); });
    desktop_->preference("appearance", "dark");
    auto *shortcut = window_->findChild<QObject *>("quickTextureExport");
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_COMPARE(desktop_->asset().value("path").toString(), small_ + "/唯一图片.png");
    QTRY_VERIFY(shortcut && shortcut->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(shortcut, "triggered"));
    QQuickWindow *tool{};
    const auto locate = [&] {
      for (auto *w : QGuiApplication::topLevelWindows())
        if (w->objectName() == "quickExportWindow" && w->isVisible())
          tool = qobject_cast<QQuickWindow *>(w);
      return tool != nullptr;
    };
    QTRY_VERIFY(locate());
    const auto cleanup = qScopeGuard([&] { tool->close(); window_->showNormal(); });
    const auto darkEdge = [](QWindow *w) {
      const auto hwnd = reinterpret_cast<HWND>(w->winId());
      RECT frame{};
      if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))) return false;
      if (IsZoomed(hwnd)) {
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor))
          IntersectRect(&frame, &frame, &monitor.rcWork);
      }
      RECT client{};
      POINT origin{};
      if (!GetClientRect(hwnd, &client) || !ClientToScreen(hwnd, &origin)) return false;
      OffsetRect(&client, origin.x, origin.y);
      // The old check sampled only the outer DWM pixel. A dark DWM outline
      // can hide a white non-client strip one pixel further in (Win11 23H2).
      // Require content coverage as well as checking the complete edge band.
      if (client.left > frame.left || client.top > frame.top ||
          client.right < frame.right || client.bottom < frame.bottom) return false;
      MONITORINFO monitor{};
      monitor.cbSize = sizeof(monitor);
      if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
      const auto pixels = w->screen()->grabWindow(0).toImage();
      if (pixels.isNull()) return false;
      std::array<int, 4> visible{};
      int bright = 0;
      const int band = std::max(3, qRound(4 * w->devicePixelRatio()));
      for (int part = 1; part < 8; ++part) {
        const LONG x = frame.left + (frame.right - frame.left) * part / 8;
        const LONG y = frame.top + (frame.bottom - frame.top) * part / 8;
        for (int inset = 0; inset < band; ++inset) {
          const std::array<POINT, 4> points{{{x, frame.top + inset},
              {x, frame.bottom - 1 - inset}, {frame.left + inset, y},
              {frame.right - 1 - inset, y}}};
          for (std::size_t side = 0; side < points.size(); ++side) {
            const auto p = points[side];
            if (GetAncestor(WindowFromPoint(p), GA_ROOT) != hwnd) continue;
            const QPoint point(p.x - monitor.rcMonitor.left, p.y - monitor.rcMonitor.top);
            if (!pixels.rect().contains(point)) continue;
            const auto rgb = pixels.pixel(point);
            ++visible[side];
            if (qRed(rgb) > 195 && qGreen(rgb) > 195 && qBlue(rgb) > 195) ++bright;
          }
        }
      }
      return std::all_of(visible.begin(), visible.end(), [band](int n) { return n >= 3 * band; }) && bright == 0;
    };
    const auto saveNativeFrame = [this](QWindow *w, const QString &state) {
      const auto hwnd = reinterpret_cast<HWND>(w->winId());
      RECT frame{};
      MONITORINFO monitor{};
      monitor.cbSize = sizeof(monitor);
      if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) ||
          !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
      IntersectRect(&frame, &frame, &monitor.rcMonitor);
      // grabWindow(hwnd)/QQuickWindow::grabWindow omit non-client pixels.
      // Crop the actual desktop capture using physical DWM frame bounds.
      const auto desktop = w->screen()->grabWindow(0).toImage();
      const QRect crop(frame.left - monitor.rcMonitor.left, frame.top - monitor.rcMonitor.top,
                       frame.right - frame.left, frame.bottom - frame.top);
      const auto name = w == window_ ? QStringLiteral("main") : QStringLiteral("export");
      return !desktop.isNull() && desktop.copy(crop).save(root_ + "/native-frame-" + name + "-" + state + ".png");
    };
    for (QQuickWindow *w : std::array<QQuickWindow *, 2>{window_, tool}) {
      // The transient export window stays above its owner and can obscure the
      // main window's edges even when Windows reports the owner as active.
      if (w == window_)
        tool->hide();
      else
        tool->show();
      // Keep every sampled edge on screen at higher scale factors.
      const auto area = w->screen()->availableGeometry().adjusted(12, 12, -12, -12);
      w->resize((w->size() + QSize(16, 12)).boundedTo(area.size()));
      w->setPosition(area.topLeft());
      w->raise();
      w->requestActivate();
      QTRY_VERIFY(w->isActive());
      // This test samples the physical desktop. Keep its four measured edges
      // exposed even when another application has a topmost window.
      const auto hwnd = reinterpret_cast<HWND>(w->winId());
      const bool wasTopmost = GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST;
      constexpr auto keepBounds = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
      QVERIFY(SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, keepBounds));
      const auto restoreZOrder = qScopeGuard([&] {
        if (!wasTopmost && IsWindow(hwnd))
          SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, keepBounds);
      });
      QTRY_VERIFY(darkEdge(w));
      QVERIFY(saveNativeFrame(w, "focused"));
      w->showMaximized();
      QTRY_COMPARE(w->visibility(), QWindow::Maximized);
      QTRY_VERIFY(darkEdge(w));
      QVERIFY(saveNativeFrame(w, "maximized"));
      w->showNormal();
      QTRY_COMPARE(w->visibility(), QWindow::Windowed);
      QTRY_VERIFY(darkEdge(w));
      QVERIFY(saveNativeFrame(w, "restored"));
      w->hide();
      w->show();
      QTRY_VERIFY(darkEdge(w));
      QVERIFY(saveNativeFrame(w, "reshown"));
      // Focus a small window over the interior. Activating the other large
      // window can cover the edge pixels this assertion needs to sample.
      QWindow focusTarget;
      focusTarget.setFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
      focusTarget.setGeometry(QRect(w->geometry().center(), QSize(48, 48)));
      focusTarget.show();
      focusTarget.raise();
      focusTarget.requestActivate();
      QTRY_VERIFY(focusTarget.isActive() && !w->isActive());
      QTRY_VERIFY(darkEdge(w));
      QVERIFY(saveNativeFrame(w, "inactive"));
    }
#else
    QSKIP("Requires Windows and the image workspace");
#endif
  }
  void nativeCaptionHitPurity() {
#ifdef Q_OS_WIN
    window_->showNormal();
    window_->resize(1600,900);
    QTest::qWait(100);
    auto *chrome=window_->findChild<QObject *>("nativeWindowChrome");
    auto *filter=dynamic_cast<QAbstractNativeEventFilter *>(chrome);
    QVERIFY(filter);
    auto *bar=item("topBar");QVERIFY(bar);
    const auto pureClient=[&](const QPointF &scene) {
      const auto hwnd=reinterpret_cast<HWND>(window_->winId());
      POINT point{qRound(scene.x()*window_->devicePixelRatio()),qRound(scene.y()*window_->devicePixelRatio())};
      if(!ClientToScreen(hwnd,&point))return false;
      MSG message{};message.hwnd=hwnd;message.message=WM_NCHITTEST;
      message.lParam=MAKELPARAM(point.x,point.y);
      qintptr result=-999;
      // A client control must be handled here, not delegated to Qt's
      // expanded-caption hit test (which samples physical button state and
      // synchronously dispatches mouse events/window actions).
      return filter->nativeEventFilter("windows_generic_MSG",&message,&result)&&result==HTCLIENT;
    };
    int controls=0;
    for(auto *control:bar->childItems())
      if(control->isVisible()&&control->property("pressed").isValid()) {
        ++controls;
        QVERIFY2(pureClient(control->mapToScene(QPointF(control->width()/2,control->height()/2))),
          "QML title-bar controls must return handled HTCLIENT without platform side effects");
      }
    QVERIFY(controls>0);
    auto *menu=item("applicationMenuButton");QVERIFY(menu);
    const auto dismiss=qScopeGuard([&]{
      // This test inspects hit-test purity, not keyboard dismissal. The
      // preceding capture probe may own activation, so Escape is unreliable.
      for (auto *child : menu->children())
        if (child->property("opened").isValid())
          QMetaObject::invokeMethod(child, "close");
    });
    QVERIFY(QMetaObject::invokeMethod(menu,"clicked"));
    QTRY_VERIFY(pureClient(bar->mapToScene(QPointF(400,bar->height()/2))));
#else
    QSKIP("Windows native hit purity");
#endif
  }
  void nativeWindowCaptionHitTesting() {
#ifdef Q_OS_WIN
    window_->showNormal();
    window_->resize(1600, 900);
    QTest::qWait(60);
    // Escape is delivered to a focused popup, not an inactive window.
    // Exposure and popup visibility do not establish keyboard focus.
    window_->requestActivate();
    QTRY_VERIFY(window_->isActive());
    auto *bar = item("topBar");
    auto *menu = item("applicationMenuButton");
    QVERIFY(bar);
    QVERIFY(menu);
    QObject *popup=nullptr;
    for(auto *child:menu->children())
      if(child->property("opened").isValid()) { popup=child;break; }
    QVERIFY(popup);
    QJsonArray focusTrace;
    const auto recordFocus=[&](const char *stage) {
      auto *focus=window_->activeFocusItem();
      focusTrace.append(QJsonObject{{"stage",stage},{"windowActive",window_->isActive()},
        {"focusClass",focus?focus->metaObject()->className():"null"},
        {"focusName",focus?focus->objectName():QString()},
        {"popupVisible",popup->property("visible").toBool()},
        {"popupOpened",popup->property("opened").toBool()},
        {"popupActiveFocus",popup->property("activeFocus").toBool()}});
    };
    bool captionPassed=false;
    const auto focusEvidence=qScopeGuard([&] {
      recordFocus("final");
      evidence_["caption_popup_focus"]=focusTrace;
      if(!captionPassed)
        qWarning().noquote()<<"CAPTION_POPUP_FAILURE_EVIDENCE"<<QJsonDocument(focusTrace).toJson(QJsonDocument::Compact);
    });
    const auto hit = [this](const QPointF &scene) {
      const auto hwnd = reinterpret_cast<HWND>(window_->winId());
      POINT point{qRound(scene.x() * window_->devicePixelRatio()),
                  qRound(scene.y() * window_->devicePixelRatio())};
      if (!ClientToScreen(hwnd, &point))
        return LRESULT{-1};
      return SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(point.x, point.y));
    };
    const auto caption = [&] { return bar->mapToScene(QPointF(400, bar->height() / 2)); };
    QCOMPARE(hit(caption()), LRESULT{HTCAPTION});
    for (auto *control : bar->childItems()) {
      if (control->isVisible() && control->property("pressed").isValid())
        // A DPI/size change can still have a pending layout polish. Verify
        // the same client hit after that bounded settling period.
        QTRY_VERIFY2(hit(control->mapToScene(QPointF(control->width() / 2, control->height() / 2))) == LRESULT{HTCLIENT},
            qPrintable(QString("control=%1 x=%2 y=%3 width=%4 height=%5 dpr=%6")
                .arg(control->objectName()).arg(control->x()).arg(control->y())
                .arg(control->width()).arg(control->height()).arg(window_->devicePixelRatio())));
    }
    // A popup must receive the outside click rather than starting a window drag.
    QVERIFY(QMetaObject::invokeMethod(menu, "clicked"));
    QTRY_COMPARE(hit(caption()), LRESULT{HTCLIENT});
    recordFocus("opened-before-focus-check");
    QTRY_VERIFY(popup->property("opened").toBool());
    QTRY_VERIFY(popup->property("activeFocus").toBool());
    recordFocus("before-escape");
    QTest::keyClick(window_, Qt::Key_Escape);
    recordFocus("after-escape");
    QTRY_COMPARE(hit(caption()), LRESULT{HTCAPTION});
    window_->showMaximized();
    QTRY_COMPARE(window_->visibility(), QWindow::Maximized);
    QCOMPARE(hit(caption()), LRESULT{HTCAPTION});
    window_->showNormal();
    QTRY_COMPARE(window_->visibility(), QWindow::Windowed);
    QCOMPARE(hit(caption()), LRESULT{HTCAPTION});
    // Reinstalling after discovery of a preview window is harmless.
    installWindowChrome(window_);
    QCOMPARE(window_->findChildren<QObject *>("nativeWindowChrome", Qt::FindDirectChildrenOnly).size(), 1);
    captionPassed=true;
#else
    QSKIP("Windows native caption handling");
#endif
  }
  void nativeCaptionResizeHitPurity() {
#ifdef Q_OS_WIN
    QQuickWindow probe;
    const auto retire=qScopeGuard([&]{probe.hide();probe.releaseResources();});
    probe.setFlags(window_->flags());probe.resize(1280,800);probe.show();
    installWindowChrome(&probe);
    QVERIFY(QTest::qWaitForWindowExposed(&probe));
    auto *filter=dynamic_cast<QAbstractNativeEventFilter *>(probe.findChild<QObject *>("nativeWindowChrome"));
    QVERIFY(filter);
    const auto hwnd=reinterpret_cast<HWND>(probe.winId());RECT r{};
    QVERIFY(GetWindowRect(hwnd,&r));
    const int middleX=(r.left+r.right)/2,middleY=(r.top+r.bottom)/2;
    const QList<QPair<QPoint,int>> cases={
      {{r.left+1,r.top+1},HTTOPLEFT},{{middleX,r.top+1},HTTOP},
      {{r.right-2,r.top+1},HTTOPRIGHT},{{r.left+1,middleY},HTLEFT},
      {{r.right-2,middleY},HTRIGHT},{{r.left+1,r.bottom-2},HTBOTTOMLEFT},
      {{middleX,r.bottom-2},HTBOTTOM},{{r.right-2,r.bottom-2},HTBOTTOMRIGHT}};
    for(const auto &entry:cases){
      MSG message{};message.hwnd=hwnd;message.message=WM_NCHITTEST;
      message.lParam=MAKELPARAM(entry.first.x(),entry.first.y());qintptr hit=0;
      QVERIFY2(filter->nativeEventFilter("windows_generic_MSG",&message,&hit),
        "Resize hit queries must not reach Qt's stateful expanded-client fallback");
      QCOMPARE(hit,qintptr(entry.second));
      QCOMPARE(SendMessageW(hwnd,WM_NCHITTEST,0,message.lParam),LRESULT(entry.second));
    }
    RECT client{};QVERIFY(GetClientRect(hwnd,&client));POINT origin{};
    QVERIFY(ClientToScreen(hwnd,&origin));const UINT dpi=GetDpiForWindow(hwnd);
    const int height=GetSystemMetricsForDpi(SM_CXSIZEFRAME,dpi)+
        GetSystemMetricsForDpi(SM_CXPADDEDBORDER,dpi)+GetSystemMetricsForDpi(SM_CYCAPTION,dpi);
    const int width=int(height*1.5);
    for(int i=1;i<=3;++i){
      MSG message{};message.hwnd=hwnd;message.message=WM_NCHITTEST;
      message.lParam=MAKELPARAM(origin.x+client.right-width*i,origin.y+height/2);qintptr hit=0;
      QVERIFY2(filter->nativeEventFilter("windows_generic_MSG",&message,&hit),
        "Adjacent caption rectangles must not leave a stateful one-pixel gap");
      QVERIFY(hit==HTCLOSE||hit==HTMAXBUTTON||hit==HTMINBUTTON);
    }
    // Cover the entire caption/client seam, including pixels beyond the
    // button rectangle. A point without a QML title region is ordinary client.
    for(int y=height-2;y<=height+12;y+=2)
      for(int x=client.right-width*3;x<client.right-width/2;x+=3){
        MSG message{};message.hwnd=hwnd;message.message=WM_NCHITTEST;
        message.lParam=MAKELPARAM(origin.x+x,origin.y+y);qintptr hit=0;
        QVERIFY2(filter->nativeEventFilter("windows_generic_MSG",&message,&hit),
          "The complete caption/client seam must bypass Qt's stateful fallback");
        QVERIFY(hit==HTCLIENT||hit==HTCLOSE||hit==HTMAXBUTTON||hit==HTMINBUTTON);
      }
    probe.showMaximized();QTRY_VERIFY(IsZoomed(hwnd));
    QVERIFY(GetWindowRect(hwnd,&r));origin={0,0};QVERIFY(ClientToScreen(hwnd,&origin));
    if(r.top<origin.y){
      MSG message{};message.hwnd=hwnd;message.message=WM_NCHITTEST;
      message.lParam=MAKELPARAM((r.left+r.right)/2,r.top);qintptr hit=0;
      QVERIFY(filter->nativeEventFilter("windows_generic_MSG",&message,&hit));
      QCOMPARE(hit,qintptr(HTNOWHERE));
    }
#else
    QSKIP("Windows resize hit purity");
#endif
  }
  void nativeCaptionButtonsRelease() {
#ifdef Q_OS_WIN
    QQuickWindow probe;
    const auto retireProbe=qScopeGuard([&] {
      // Also runs on every QTRY/QVERIFY early return. Stop render/exposure
      // work before tearing down the temporary native-window probe.
      probe.hide();
      probe.releaseResources();
      window_->requestActivate();
    });
    probe.setFlags(window_->flags());
    probe.resize(1280, 800);
    probe.show();
    probe.requestActivate();
    installWindowChrome(&probe);
    struct CloseGuard : QObject {
      int closes{};
      bool eventFilter(QObject *, QEvent *event) override {
        if (event->type() != QEvent::Close) return false;
        ++closes;
        event->ignore();
        return true;
      }
    } guard;
    probe.installEventFilter(&guard);
    QTest::qWait(100);
    const auto hwnd = reinterpret_cast<HWND>(probe.winId());
    auto *nativeChrome=dynamic_cast<QAbstractNativeEventFilter *>(probe.findChild<QObject *>("nativeWindowChrome"));
    QVERIFY(nativeChrome);
    const auto ownedHit=[&](QPoint point){
      MSG message{};message.hwnd=hwnd;message.message=WM_NCHITTEST;
      message.lParam=MAKELPARAM(point.x(),point.y());qintptr hit=0;
      // A blank probe has no QML drag region. Candidate scans must not enter
      // Qt's default hit test, which samples physical buttons and dispatches
      // synchronous mouse/window actions. Verify the chosen center natively.
      return nativeChrome->nativeEventFilter("windows_generic_MSG",&message,&hit)?int(hit):0;
    };
    CaptionEvidence evidence(hwnd);
    const auto publishFailure=qScopeGuard([&]{
      if(QTest::currentTestFailed())
        qInfo().noquote()<<"CAPTION_FAILURE_EVIDENCE"<<evidence.json();
    });
    const auto buttonPoint = [&](int wanted) {
      RECT rect{};
      MONITORINFO monitor{}; monitor.cbSize=sizeof(monitor);
      if (!GetWindowRect(hwnd,&rect) ||
          !GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&monitor))
        return QPoint(-1,-1);
      // Maximized HWND rectangles include invisible frame pixels outside the
      // monitor. Choose the center of the visible native hit region, not its
      // first border pixel; keep fractional display scaling intact.
      const qreal scale=probe.devicePixelRatio();
      const int left=std::max(int(monitor.rcMonitor.left),int(rect.right)-qCeil(180*scale));
      const int right=std::min(int(monitor.rcMonitor.right),int(rect.right));
      const int top=std::max(int(monitor.rcMonitor.top),int(rect.top));
      const int bottom=std::min(int(monitor.rcMonitor.bottom),int(rect.top)+qCeil(48*scale));
      QRect hits;
      for (int y=top; y<bottom; y+=3)
        for (int x=left; x<right; x+=3)
          if (ownedHit(QPoint(x,y))==wanted)
            hits=hits.united(QRect(x,y,1,1));
      const auto center=hits.center();
      if (hits.isEmpty() || SendMessageW(hwnd,WM_NCHITTEST,0,
          MAKELPARAM(center.x(),center.y()))!=wanted)
        return QPoint(-1,-1);
      return center;
    };
    const auto down = [&](int hit, QPoint point) {
      evidence.checkpoint("before-down",point,ownedHit(point));
      // Native input passes the dispatcher filter as a queued message.
      // SendMessage bypasses that filter and enters Windows' modal tracking.
      PostMessageW(hwnd, WM_NCLBUTTONDOWN, hit, MAKELPARAM(point.x(),point.y()));
      QTest::qWait(10);
    };
    const auto up = [&](QPoint screen) {
      evidence.checkpoint("before-up",screen,ownedHit(screen));
      POINT client{screen.x(),screen.y()};
      ScreenToClient(hwnd,&client);
      PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(client.x,client.y));
      QTest::qWait(10);
    };
    for (const int hit : {HTCLOSE, HTMAXBUTTON, HTMINBUTTON}) {
      const auto point = buttonPoint(hit);
      QVERIFY2(point != QPoint(-1,-1), qPrintable(QString("No native caption hit %1").arg(hit)));
      down(hit, point);
      QTest::qWait(50);
      QCOMPARE(guard.closes, 0);
      QVERIFY(!IsZoomed(hwnd) && !IsIconic(hwnd));
      QCOMPARE(GetCapture(), hwnd);
      // Dragging out and releasing cancels all three buttons.
      RECT rect{};
      GetWindowRect(hwnd,&rect);
      up(QPoint(rect.left+300, rect.top+200));
      QTest::qWait(30);
      QCOMPARE(guard.closes, 0);
      QVERIFY(!IsZoomed(hwnd) && !IsIconic(hwnd));
      // Losing capture/cancelling must not leave an armed button.
      down(hit, point);
      SendMessageW(hwnd, WM_CANCELMODE, 0, 0);
      up(point);
      QTest::qWait(30);
      QCOMPARE(guard.closes, 0);
      QVERIFY(!IsZoomed(hwnd) && !IsIconic(hwnd));
    }
    auto point = buttonPoint(HTMAXBUTTON);
    QVERIFY(point != QPoint(-1,-1));
    down(HTMAXBUTTON,point); up(point);
    QTRY_VERIFY(IsZoomed(hwnd));
    point = buttonPoint(HTMAXBUTTON);
    QVERIFY(point != QPoint(-1,-1));
    MONITORINFO monitor{};monitor.cbSize=sizeof(monitor);
    QVERIFY(GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&monitor));
    const POINT physical{point.x(),point.y()};
    QVERIFY2(PtInRect(&monitor.rcMonitor,physical),
      "Caption input must target a physically reachable point, not the invisible maximized frame");
    down(HTMAXBUTTON,point);
    QTest::qWait(30);
    QVERIFY(IsZoomed(hwnd));
    up(point);
    QTRY_VERIFY(!IsZoomed(hwnd));
    point = buttonPoint(HTMINBUTTON);
    QVERIFY(point != QPoint(-1,-1));
    down(HTMINBUTTON,point); up(point);
    QTRY_VERIFY(IsIconic(hwnd));
    probe.showNormal();
    QTRY_VERIFY(!IsIconic(hwnd));
    point = buttonPoint(HTCLOSE);
    QVERIFY(point != QPoint(-1,-1));
    down(HTCLOSE,point);
    QTest::qWait(30);
    QCOMPARE(guard.closes,0);
    up(point);
    QTRY_COMPARE(guard.closes,1);
    probe.removeEventFilter(&guard);
#else
    QSKIP("Windows caption buttons");
#endif
  }
  void paneFocusRecovery() {
    window_->resize(1600, 900);
    QVERIFY(QMetaObject::invokeMethod(item("workspace"), "navigate", Q_ARG(QVariant, "assets")));
    desktop_->preference("thumbnails", false);
    desktop_->navigate(fixture_);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("focusMode", false);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("filesVisible", true);
    QTest::qWait(60);
    const auto collapseButton = [&]() -> QQuickItem * {
      for (auto *candidate : window_->findChildren<QQuickItem *>())
        if (candidate->isVisible() &&
            (candidate->objectName() == "collapseFiles" || candidate->objectName() == "inspectorRail"))
          return candidate;
      return nullptr;
    };
    auto *collapse = collapseButton();
    QVERIFY(collapse);
    collapse->forceActiveFocus();
    QMetaObject::invokeMethod(collapse, "clicked");
    auto *rail = item("fileRail");
    QVERIFY(rail);
    QTRY_VERIFY(rail->hasActiveFocus());
    QMetaObject::invokeMethod(rail, "clicked");
    QTest::qWait(100);
    save("files-address-restored");
    auto *address = item("address");
    QTRY_VERIFY((address = item("address")));
    QTRY_VERIFY(address->hasActiveFocus());
    address->setProperty("text", "Z:/unsubmitted-location");
    QTest::keyClick(window_, Qt::Key_Escape);
    collapse = collapseButton();
    QVERIFY(collapse);
    QTRY_VERIFY(window_->activeFocusItem() && window_->activeFocusItem()->objectName() == "breadcrumbName");
    QCOMPARE(desktop_->directory(), fixture_);
    QMetaObject::invokeMethod(collapse, "clicked");
    QTRY_VERIFY(rail->hasActiveFocus());
    QMetaObject::invokeMethod(rail, "clicked");
    QTRY_VERIFY(address->hasActiveFocus());
    QCOMPARE(address->property("text").toString(), fixture_);
    constexpr int drawerWidth = 1000;
    window_->resize(drawerWidth, 800);
    QTRY_VERIFY(rail->isVisible());
    auto *drawer = window_->findChild<QObject *>("fileDrawer");
    QVERIFY(drawer);
    QMetaObject::invokeMethod(rail, "clicked");
    QTRY_VERIFY(drawer->property("opened").toBool());
    address = item("address");
    QVERIFY(address);
    QTRY_VERIFY(address->hasActiveFocus());
    address->setProperty("text", "Z:/unsubmitted-location");
    QTest::keyClick(window_, Qt::Key_Escape);
    QVERIFY(drawer->property("opened").toBool());
    collapse = collapseButton();
    QVERIFY(collapse);
    QTRY_VERIFY(window_->activeFocusItem() && window_->activeFocusItem()->objectName() == "breadcrumbName");
    QCOMPARE(desktop_->directory(), fixture_);
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!drawer->property("opened").toBool());
    QTRY_VERIFY(!drawer->property("visible").toBool());
    QTRY_VERIFY(rail->hasActiveFocus());
    QMetaObject::invokeMethod(rail, "clicked");
    QTRY_VERIFY(drawer->property("opened").toBool());
    collapse = collapseButton();
    QVERIFY(collapse);
    collapse->forceActiveFocus();
    QMetaObject::invokeMethod(collapse, "clicked");
    QTRY_VERIFY(!drawer->property("opened").toBool());
    QTRY_VERIFY(!drawer->property("visible").toBool());
    QTRY_VERIFY(rail->hasActiveFocus());
    const auto session = desktop_->sessionRevision();
    for (auto width : {1600, drawerWidth}) {
      window_->resize(width, 900);
      workspace->setProperty("focusMode", true);
      QTest::qWait(60);
      QVERIFY(window_->activeFocusItem() &&
              window_->activeFocusItem()->isVisible());
      QVERIFY(!item("navigationRail"));
      QVERIFY(!item("fileRail"));
      QTest::keyClick(window_, Qt::Key_L, Qt::ControlModifier);
      if (width == drawerWidth)
        QTRY_VERIFY(drawer->property("opened").toBool());
      address = item("address");
      QTRY_VERIFY((address = item("address")));
      QTRY_VERIFY(address->hasActiveFocus());
      QCOMPARE(desktop_->sessionRevision(), session);
      if (width == drawerWidth) {
        QTest::keyClick(window_, Qt::Key_Escape);
        QTest::keyClick(window_, Qt::Key_Escape);
        QTRY_VERIFY(!drawer->property("opened").toBool());
    QTRY_VERIFY(!drawer->property("visible").toBool());
      }
    }
    window_->resize(1600, 900);
    workspace->setProperty("focusMode", true);
    QTest::qWait(60);
    auto *exitFocus = item("globalFocusPreview");
    QVERIFY(exitFocus);
    exitFocus->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!workspace->property("focusMode").toBool());
    QTRY_VERIFY(window_->activeFocusItem() &&
                window_->activeFocusItem()->isVisible());
    QCOMPARE(desktop_->sessionRevision(), session);
  }
  void focusRestoresFileScroll_data() {
    QTest::addColumn<int>("entries");
    QTest::newRow("short-overflow") << 9;
    QTest::newRow("long-overflow") << 16;
  }
  void focusRestoresFileScroll() {
    QFETCH(int, entries);
    window_->resize(1600, 908);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("focusMode", false);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("filesVisible", true);
    desktop_->preference("thumbnails", false);
    const auto folder = root_ + QString("/focus-scroll-%1").arg(entries);
    QVERIFY(QDir().mkpath(folder));
    QImage image(8, 8, QImage::Format_RGBA8888);
    image.fill(Qt::cyan);
    for (int i = 0; i < entries; ++i)
      QVERIFY(image.save(folder + QString("/sample%1.png").arg(i)));
    desktop_->navigate(folder);
    QTRY_COMPARE(desktop_->count(), entries);
    QTRY_VERIFY(idle());
    auto *list = item("fileList");
    QVERIFY(list);
    QTRY_VERIFY(list->property("contentHeight").toDouble() > list->height() + 1);
    // Directory restoration completes on the first rendered frame. Decoder idle
    // alone does not mean the saved scroll offset has been applied.
    QTRY_VERIFY(!item("filesPane")->property("restorePending").toBool());
    for (int round = 0; round < 3; ++round) {
      QSignalSpy layoutFrame(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!layoutFrame.isEmpty());
      QVERIFY(QMetaObject::invokeMethod(list, "forceLayout"));
      QTRY_VERIFY(list->property("contentHeight").toDouble() > list->height() + 1);
      const auto position = list->property("originY").toDouble()
                          + list->property("contentHeight").toDouble() - list->height();
      list->setProperty("contentY", position);
      QTest::qWait(50);
      const auto before = list->property("contentY").toDouble();
      QVERIFY(before > list->property("originY").toDouble() + 1);
      QVERIFY(QMetaObject::invokeMethod(item("globalFocusPreview"), "clicked"));
      QTRY_VERIFY(workspace->property("focusMode").toBool());
      QTest::qWait(50);
      QVERIFY(QMetaObject::invokeMethod(item("globalFocusPreview"), "clicked"));
      QTRY_VERIFY(!workspace->property("focusMode").toBool());
      QTRY_VERIFY(!item("filesPane")->property("restorePending").toBool());
      QCOMPARE(list->property("contentY").toDouble(), before);
    }
  }
  void drawerHistoryShortcuts() {
    window_->resize(960, 800);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("focusMode", false);
    QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, "assets")));
    QTRY_VERIFY(workspace->property("narrow").toBool());
    const auto parent = root_ + "/drawer-history";
    const auto child = parent + "/child";
    QVERIFY(QDir().mkpath(child));
    desktop_->navigate(parent);
    QTRY_COMPARE(desktop_->directory(), parent);
    QTRY_VERIFY(idle());
    desktop_->navigate(child);
    QTRY_COMPARE(desktop_->directory(), child);
    QTRY_VERIFY(idle());
    QVERIFY(QMetaObject::invokeMethod(workspace, "openAddress"));
    auto *drawer = window_->findChild<QObject *>("fileDrawer");
    QVERIFY(drawer);
    const auto cleanup = qScopeGuard([&] {
      QMetaObject::invokeMethod(drawer, "close");
      QTRY_VERIFY(!drawer->property("visible").toBool());
      window_->resize(1600, 900);
    });
    QTRY_VERIFY(drawer->property("opened").toBool());
    auto *address = item("address");
    QVERIFY(address);
    QTRY_VERIFY(address->hasActiveFocus());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!address->hasActiveFocus());
    QVERIFY(drawer->property("opened").toBool());
    QTest::keyClick(window_, Qt::Key_Left, Qt::AltModifier);
    QTRY_COMPARE(desktop_->directory(), parent);
    QTRY_VERIFY(idle());
    QTest::keyClick(window_, Qt::Key_Right, Qt::AltModifier);
    QTRY_COMPARE(desktop_->directory(), child);
    QTRY_VERIFY(idle());
    QTest::keyClick(window_, Qt::Key_Up, Qt::AltModifier);
    QTRY_COMPARE(desktop_->directory(), parent);
  }
  void parentNavigationKeepsSession() {
    const auto parent = root_ + "/parent-navigation";
    const auto current = parent + "/current";
    QVERIFY(QDir().mkpath(current));
    QVERIFY(QDir().mkpath(parent + "/sibling"));
    QImage image(64, 64, QImage::Format_RGBA8888);
    image.fill(Qt::cyan);
    QVERIFY(image.save(current + "/sample.png"));
    desktop_->navigate(current);
    QTRY_COMPARE(desktop_->directory(), current);
    QTRY_COMPARE(desktop_->count(), 1);
    desktop_->openPath(current + "/sample.png");
    QTRY_VERIFY(idle());
    const auto session = desktop_->sessionRevision();
    desktop_->parentDirectory();
    QTRY_COMPARE(desktop_->directory(), parent);
    QTRY_COMPARE(desktop_->count(), 2);
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->sessionRevision(), session);
    desktop_->history(-1);
    QTRY_COMPARE(desktop_->directory(), current);
    QTRY_COMPARE(desktop_->count(), 1);
    QCOMPARE(desktop_->sessionRevision(), session);
    desktop_->navigate(fixture_);
    QTRY_COMPARE(desktop_->count(), 10024);
    QTRY_VERIFY(idle());
  }
#ifdef FORMAVIEW_IMAGE_UI
  void pixelCompressionDescription_data() {
    QTest::addColumn<QString>("format");
    QTest::addColumn<bool>("blockCompressed");
    QTest::newRow("tga-raw") << QString("tga") << false;
    QTest::newRow("tga-rle") << QString("tga-rle") << false;
    QTest::newRow("dds-raw") << QString("dds") << false;
    QTest::newRow("dds-bc1") << QString("dds") << true;
  }
  void pixelCompressionDescription() {
    QFETCH(QString, format);
    QFETCH(bool, blockCompressed);
    // Independent, constant-red fixtures: no production encoder involved.
    QByteArray bytes;
    if (format.startsWith("tga")) {
      bytes = QByteArray::fromHex("000002000000000000000000040004001820");
      if (format == "tga-rle") {
        bytes[2] = 10;
        for (int row = 0; row < 4; ++row)
          bytes += QByteArray::fromHex("830000ff");
      } else {
        for (int i = 0; i < 16; ++i) bytes += QByteArray::fromHex("0000ff");
      }
    } else {
      QDataStream header(&bytes, QIODevice::WriteOnly);
      header.setByteOrder(QDataStream::LittleEndian);
      header << quint32(0x20534444) << quint32(124)
             << quint32(blockCompressed ? 0x81007 : 0x100f)
             << quint32(4) << quint32(4) << quint32(blockCompressed ? 8 : 16)
             << quint32(0) << quint32(0);
      for (int i = 0; i < 11; ++i) header << quint32(0);
      header << quint32(32) << quint32(blockCompressed ? 4 : 0x41)
             << quint32(blockCompressed ? 0x31545844 : 0)
             << quint32(blockCompressed ? 0 : 32)
             << quint32(blockCompressed ? 0 : 0xff)
             << quint32(blockCompressed ? 0 : 0xff00)
             << quint32(blockCompressed ? 0 : 0xff0000)
             << quint32(blockCompressed ? 0 : 0xff000000)
             << quint32(0x1000) << quint32(0) << quint32(0) << quint32(0) << quint32(0);
      QCOMPARE(bytes.size(), 128);
      if (blockCompressed) bytes += QByteArray::fromHex("00f8000000000000");
      else for (int i = 0; i < 16; ++i) bytes += QByteArray::fromHex("ff0000ff");
    }
    const auto path = small_ + "/" + QTest::currentDataTag() +
                      (format.startsWith("tga") ? ".tga" : ".dds");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(bytes), bytes.size());
    file.close();
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    desktop_->openPath(path);
    QTRY_VERIFY_WITH_TIMEOUT((!session->busy() && session->path() == path) ||
                                !session->error().isEmpty(), 10000);
    QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
    QCOMPARE(session->path(), path);
    session->setting("channel", -1);
    session->setting("colour", false);
    session->setting("composite", false);
    session->sample(0, 0);
    QVERIFY(session->pixel()["valid"].toBool());
    const auto channels = session->pixel()["source"].toList();
    const auto display = session->pixel()["display"].toList();
    for (int component = 0; component < 3; ++component) {
      const auto name = QStringList{"R", "G", "B"}[component];
      const auto found = std::find_if(channels.begin(), channels.end(), [&](const auto &c) {
        return c.toMap()["name"].toString() == name;
      });
      QVERIFY(found != channels.end());
      QCOMPARE(found->toMap()["source"].toString().toDouble(),
               component == 0 ? (blockCompressed ? 1. : 255.) : 0.);
      QCOMPARE(found->toMap()["interpreted"].toString().toDouble(), component == 0 ? 1. : 0.);
      QCOMPARE(display[component].toString().toDouble(), component == 0 ? 1. : 0.);
    }
    auto *toggle = item("pixelToggle");
    QVERIFY(toggle);
    toggle->setProperty("checked", true);
    auto *description = item("pixelSourceDescription");
    QVERIFY(description);
    QTRY_VERIFY(description->isVisible());
    QTest::qWait(60);
    save(QString("pixel-compression-") + QTest::currentDataTag());
    evidence_[QString("pixel-compression-") + QTest::currentDataTag()] =
        QJsonObject{{"pixel", QJsonObject::fromVariantMap(session->pixel())},
                    {"label", description->property("text").toString()},
                    {"block", session->info()["block"].toString()}};
    QCOMPARE(description->property("text").toString().contains("BC"), blockCompressed);
    QCOMPARE(!session->info()["block"].toString().isEmpty(), blockCompressed);
    toggle->setProperty("checked", false);
  }
  void imageSwitchKeepsViewportGeometry() {
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("focusMode", false);
    window_->resize(1600, 900);
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    const auto first = small_ + "/switch-first.bmp";
    const auto second = small_ + "/switch-second.bmp";
    QImage image(2048, 2048, QImage::Format_RGB888);
    image.fill(Qt::blue);
    QVERIFY(image.save(first));
    image.fill(Qt::green);
    QVERIFY(image.save(second));
    desktop_->openPath(first);
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == first && !session->busy(), 10000);
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    QTest::qWait(80);
    const auto height = view->height();
    const auto zoom = view->zoom();
    QList<qreal> heights;
    const auto connection = connect(view, &QQuickItem::heightChanged, view,
                                    [&] { heights.append(view->height()); });
    const auto disconnectHeight = qScopeGuard([&] { disconnect(connection); });
    for (const auto &path : {second, first, second}) {
      session->open(path);
      QVERIFY(session->busy());
      session->sample(0, 0);
      QVERIFY(!session->pixel()["valid"].toBool());
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 10000);
      QCOMPARE(session->path(), path);
      QTest::qWait(40);
      QCOMPARE(view->height(), height);
      QCOMPARE(view->zoom(), zoom);
    }
    for (const auto measured : heights)
      QVERIFY2(qAbs(measured - height) < .5,
               qPrintable(QString("Transient viewport resize: %1 -> %2").arg(height).arg(measured)));
  }
  void pixelHoverKeepsReadoutAndGeometry() {
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_VERIFY(session->available() && !session->busy());
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    item("pixelToggle")->setProperty("checked", true);
    QTest::qWait(100);
    auto *pane = item("imagePane");
    QVERIFY(pane);
    session->setSamplePinned(false);
    view->fit();
    const auto height = view->height();
    const auto zoom = view->zoom();
    auto move = [&](QPointF p) {
      QTest::mouseMove(window_, view->mapToScene(p).toPoint());
      QTest::qWait(30);
    };
    for (int repeat = 0; repeat < 12; ++repeat) {
      move(view->imageRect().center());
      QTRY_VERIFY(session->pixel()["valid"].toBool());
      const auto sample = session->pixel();
      move({1, 1});
      QCOMPARE(session->pixel(), sample);
      QVERIFY(qAbs(view->height() - height) < .5);
      QVERIFY(qAbs(view->zoom() - zoom) < .00001);
    }
    const auto sample = session->pixel();
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      view->mapToScene({1, 1}).toPoint());
    QVERIFY(!pane->property("fixedSample").toBool());
    QCOMPARE(session->pixel(), sample);
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      view->mapToScene(view->imageRect().center()).toPoint());
    QVERIFY(pane->property("fixedSample").toBool());
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      view->mapToScene({1, 1}).toPoint());
    QVERIFY(pane->property("fixedSample").toBool());
    QCOMPARE(session->pixel(), sample);
    view->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Escape);
    QVERIFY(!pane->property("fixedSample").toBool());
    // Loading another image must still invalidate the previous image's sample.
    session->open(fixture_ + "/图片0.png");
    QVERIFY(!session->pixel()["valid"].toBool());
    QTRY_VERIFY(!session->busy());
    save("pixel-hover-stable");
  }
  void pinnedSampleSurvivesPaneRecreation() {
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_VERIFY(session->available() && !session->busy() &&
                session->path() == small_ + "/唯一图片.png");
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    // Earlier viewport/subresource cases may leave zoom and pan off-screen.
    session->setSamplePinned(false);
    view->fit();
    QTest::qWait(100);
    QTRY_VERIFY(!session->busy());
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                     view->mapToScene(view->imageRect().center()).toPoint());
    auto *pane = item("imagePane");
    QVERIFY(pane);
    QTRY_VERIFY(pane->property("fixedSample").toBool());
    const auto sample = session->pixel();
    auto *loader = pane->parentItem();
    QVERIFY(loader->metaObject()->indexOfProperty("active") >= 0);
    QPointer<QQuickItem> oldPane = pane;
    QVERIFY(loader->setProperty("active", false));
    QTRY_VERIFY(oldPane.isNull());
    QCOMPARE(session->pixel(), sample);
    QVERIFY(loader->setProperty("active", true));
    QTRY_VERIFY(item("imageViewport"));
    view = qobject_cast<ImageView *>(item("imageViewport"));
    pane = item("imagePane");
    QVERIFY(pane);
    QVERIFY2(pane->property("fixedSample").toBool(),
             "A replacement image pane must retain the session's pinned sample");
    QTest::mouseMove(window_, view->mapToScene(view->imageRect().topLeft() + QPointF(4, 4)).toPoint());
    QCOMPARE(session->pixel(), sample);
    save("pinned-pane-recreated");
  }
  void modelPreviewDisplayModes() {
    const auto path=qEnvironmentVariable("FORMAVIEW_MODEL_PREVIEW_SAMPLE");
    QVERIFY2(!path.isEmpty(),"Set FORMAVIEW_MODEL_PREVIEW_SAMPLE to a read-only model");
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    desktop_->openPath(path);
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == path && session->inspectable() && modelPanelsReady(),30000);
    QVERIFY2(session->error().isEmpty(),qPrintable(session->error()));
    QTRY_VERIFY(item("modelPane"));
    // The same shading choices live inline on wide viewports and in a menu on compact ones.
    QSignalSpy presented(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!presented.isEmpty());
    if (auto *inlineChoice = item("modelShadingOption1"); inlineChoice && inlineChoice->isVisible()) {
      QTest::mouseClick(window_, Qt::LeftButton, {}, inlineChoice->mapToScene(inlineChoice->boundingRect().center()).toPoint());
      QTRY_COMPARE(item("modelPane")->property("previewMode").toInt(), 1);
      auto *material = item("modelShadingOption0");
      QTest::mouseClick(window_, Qt::LeftButton, {}, material->mapToScene(material->boundingRect().center()).toPoint());
    }
    const auto initialSize = window_->size();
    const auto restoreSize = qScopeGuard([&] { window_->resize(initialSize); });
    window_->resize(1000, 760);
    QTRY_VERIFY(item("modelPreviewMode"));
    auto *button = item("modelPreviewMode");
    auto *menu = button->findChild<QObject *>("modelDisplayMenu");
    QVERIFY(menu);
    QTRY_COMPARE(menu->property("count").toInt(), 5);
    QCOMPARE(button->property("text").toString(), QString());
    QTRY_VERIFY(!button->property("hint").toString().isEmpty());
    QVERIFY(button->width() < 48);
    ModelView *view{};
    QTRY_VERIFY((view=window_->findChild<ModelView *>("modelViewport")));
    QVERIFY(!item("modelWireframe"));
    const auto original=session->frameFor(false);
    QTRY_VERIFY(view->frame == original);
    QTest::qWait(100);
    const auto camera=view->cameraState();
    int previous = 0;
    for(int mode: {1,4,2,3,0}) {
      button->forceActiveFocus();
      if (mode == 1) QTest::keyClick(window_, Qt::Key_Down);
      else QTest::mouseClick(window_, Qt::LeftButton, {}, button->mapToScene(button->boundingRect().center()).toPoint());
      QTRY_VERIFY(menu->property("opened").toBool());
      QQuickItem *selected = nullptr;
      // The popup can reposition when its implicit height resolves. Compare all
      // five positions from the same layout pass.
      const auto optionsInOrder = [&] {
        qreal lastY = -1;
        for (int index : {0,1,4,2,3}) {
          auto *option = item(("modelDisplayOption" + QByteArray::number(index)).constData());
          if (!option || option->mapToScene({0,0}).y() <= lastY) return false;
          lastY = option->mapToScene({0,0}).y();
        }
        return true;
      };
      QTRY_VERIFY(optionsInOrder());
      for (int index : {0,1,4,2,3}) {
        const auto name = "modelDisplayOption" + QByteArray::number(index);
        auto *option = item(name.constData());
        QVERIFY(option && !option->property("text").toString().isEmpty());
        QCOMPARE(option->property("checked").toBool(), previous == index);
        if (index == mode) selected = option;
      }
      if (mode == 1) {
        save("model-display-menu");
        QTest::keyClick(window_, Qt::Key_Down);
        QTest::keyClick(window_, Qt::Key_Return);
      } else {
        QTest::mouseClick(window_, Qt::LeftButton, {}, selected->mapToScene(selected->boundingRect().center()).toPoint());
      }
      QTRY_VERIFY(!menu->property("opened").toBool());
      previous = mode;
      QTRY_COMPARE(view->wireframeVisible(),mode==3);
      QTRY_COMPARE(view->shading(),mode==4 ? 3 : mode==3 ? 0 : mode);
      QCOMPARE(session->frameFor(false),original);
      QCOMPARE(view->cameraState(),camera);
      QTest::qWait(250);
      save("model-preview-mode-"+QString::number(mode));
    }
    button->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Space);
    QTRY_VERIFY(menu->property("opened").toBool());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!menu->property("opened").toBool() && button->hasActiveFocus());
    // Render-only state resets with a new document; source data are untouched.
    item("modelPane")->setProperty("previewMode",2);
    desktop_->clearAsset();
    QTRY_VERIFY(!item("modelPane"));
    desktop_->openPath(path);
    QTRY_VERIFY(item("modelPreviewMode"));
    QTRY_COMPARE(item("modelPreviewMode")->property("iconName").toString(), QString("display-shaded"));
    QCOMPARE(item("modelPane")->property("previewMode").toInt(),0);
  }
  void boundedLargeImagePreview() {
    const auto directory=qEnvironmentVariable("FORMAVIEW_LARGE_IMAGE_SAMPLES");
    QVERIFY2(!directory.isEmpty(),"Pass a read-only directory of supported large image samples");
    auto *session=qobject_cast<ImageSession *>(desktop_->image());
    for(const auto &file:QDir(directory).entryInfoList(QDir::Files,QDir::Name)) {
      if (!QStringList{"jpg","jpeg","tga","png","bmp","tif","tiff","webp","dds","exr","hdr","ico"}.contains(file.suffix().toLower()))
        continue;
      desktop_->openPath(file.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(session->path() == file.absoluteFilePath() && !session->busy(),20000);
      QVERIFY2(session->error().isEmpty(),qPrintable(session->error()));
      auto *view=qobject_cast<ImageView *>(item("imageViewport"));
      QVERIFY(view);
      QTRY_VERIFY(!session->pixels()->previewFull.isEmpty());
      QTest::qWait(500);
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && !session->refining(),20000);
      QVERIFY2(view->renderError().isEmpty(),qPrintable(view->renderError()));
      save("bounded-fit-"+file.fileName());
      view->actual();
      QTest::qWait(500);
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && !session->refining(),20000);
      QVERIFY(session->pixels()->previewRegion.width()<session->pixels()->previewFull.width());
      QVERIFY(session->pixels()->source.data_window.width<=2048);
      QVERIFY2(view->renderError().isEmpty(),qPrintable(view->renderError()));
      save("bounded-actual-"+file.fileName());
      view->pinAt(view->width()/2,view->height()/2);
      const auto clickedX = session->pixel().value("x");
      const auto clickedY = session->pixel().value("y");
      view->pick(view->width()/2 + 5, view->height()/2 + 5);
      QTRY_VERIFY_WITH_TIMEOUT(session->samplePinned(),20000);
      QCOMPARE(session->pixel().value("x"), clickedX);
      QCOMPARE(session->pixel().value("y"), clickedY);
      const auto sample=session->pixel();
      view->setPan(QPointF(200,100));
      QTest::qWait(500);
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && !session->refining(),20000);
      QCOMPARE(session->pixel(),sample);
      QVERIFY(session->samplePinned());
      QVERIFY(view->renderError().isEmpty());
      save("bounded-pan-"+file.fileName());
      for (const auto zoom : {.15,.31,.08,.75,.11}) {
        view->setZoom(zoom);
        for (int i=0;i<12;++i) {
          view->zoomAt(i%2 ? 1./1.08 : 1.08,view->width()*.37,view->height()*.61);
          view->setPan(QPointF(i*23-127,i*13-73));
          QTest::qWait(25);
          QVERIFY(session->overview());
          QVERIFY2(session->error().isEmpty(),qPrintable(session->error()));
        }
        QTest::qWait(250);
        QTRY_VERIFY_WITH_TIMEOUT(!session->refining(),20000);
        QVERIFY2(session->error().isEmpty(),qPrintable(session->error()));
        QVERIFY(view->renderError().isEmpty());
        QCOMPARE(session->pixel(),sample);
      }
      view->fit();
      QTest::qWait(250);
      QTRY_VERIFY_WITH_TIMEOUT(!session->refining(),20000);
      QVERIFY2(session->error().isEmpty(),qPrintable(session->error()));
      save("bounded-navigation-fit-"+file.fileName());
    }
  }
  void largeImageNavigationBenchmark() {
    const auto directory=qEnvironmentVariable("FORMAVIEW_LARGE_IMAGE_SAMPLES");
    QVERIFY(!directory.isEmpty());
    auto *session=qobject_cast<ImageSession *>(desktop_->image());
    QJsonArray results;
    for (const auto &file : QDir(directory).entryInfoList({"*.jpg","*.tga"},QDir::Files,QDir::Name)) {
      desktop_->openPath(file.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(session->path()==file.absoluteFilePath() && !session->busy(),20000);
      auto *view=qobject_cast<ImageView *>(item("imageViewport"));
      QVERIFY(view);
      view->setZoom(.55);
      QTest::qWait(400);
      QTRY_VERIFY_WITH_TIMEOUT(!session->refining(),20000);
      struct Timings {
        std::atomic<qint64> input{},renderedInput{};
        std::mutex mutex;
        std::vector<double> latency,intervals;
        qint64 previous{};
        QElapsedTimer elapsed;
      };
      auto timings=std::make_shared<Timings>();
      timings->elapsed.start();
      const auto sync=connect(window_,&QQuickWindow::afterSynchronizing,window_,[timings] { timings->renderedInput.store(timings->input.load()); },Qt::DirectConnection);
      const auto swap=connect(window_,&QQuickWindow::frameSwapped,window_,[timings] {
        const auto now=timings->elapsed.nsecsElapsed();
        const auto start=timings->renderedInput.load();
        std::lock_guard lock(timings->mutex);
        if (start) timings->latency.push_back(double(now-start)/1e6);
        if (timings->previous) timings->intervals.push_back(double(now-timings->previous)/1e6);
        timings->previous=now;
      },Qt::DirectConnection);
      for (int phase=0;phase<5;++phase) {
        session->viewport(QRect(401+phase*113,303+phase*47,1201+phase*29,901+phase*31),QSize(1500,1200));
        for (int i=0;i<40;++i) {
          timings->input.store(timings->elapsed.nsecsElapsed());
          view->zoomAt(i%2 ? 1./1.018 : 1.018,view->width()*.4,view->height()*.6);
          view->setPan(QPointF(std::sin((phase*40+i)*.09)*350,std::cos((phase*40+i)*.09)*200));
          QTest::qWait(8);
        }
      }
      disconnect(sync);
      disconnect(swap);
      const auto stats=[](std::vector<double> values) {
        std::sort(values.begin(),values.end());
        const auto p=[&](double rank) { return values.empty()?0.:values[std::min(values.size()-1,std::size_t(std::ceil(rank*values.size())-1))]; };
        return QJsonObject{{"samples",int(values.size())},{"p50_ms",p(.5)},{"p95_ms",p(.95)},{"p99_ms",p(.99)},{"max_ms",p(1.)}};
      };
      {
        std::lock_guard lock(timings->mutex);
        results.append(QJsonObject{{"file",file.fileName()},{"input_to_present",stats(timings->latency)},{"present_intervals",stats(timings->intervals)}});
      }
      QVERIFY2(session->error().isEmpty(),qPrintable(session->error()));
    }
    QFile output(root_+"/navigation-benchmark.json");
    QVERIFY(output.open(QIODevice::WriteOnly));
    output.write(QJsonDocument(QJsonObject{{"files",results}}).toJson());
  }
  void largePreviewKeepsWholeImageDuringNavigation() {
    const auto path=root_+"/navigation-red.jpg";
    {
      QImage image(8192,8192,QImage::Format_RGB888);
      image.fill(QColor(230,20,30));
      QVERIFY(image.save(path,"JPEG",90));
    }
    auto *session=qobject_cast<ImageSession *>(desktop_->image());
    desktop_->openPath(path);
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == path && !session->busy(),20000);
    auto *view=qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    view->actual();
    QTest::qWait(250);
    QTRY_VERIFY_WITH_TIMEOUT(!session->refining(),20000);
    QTRY_VERIFY_WITH_TIMEOUT(session->pixels()->previewRegion.width()<8192 && !session->refining(),20000);
    const auto detail=session->pixels();
    view->setPan(QPointF(15,10));
    QTest::qWait(250);
    QTRY_VERIFY_WITH_TIMEOUT(!session->refining(),20000);
    QCOMPARE(session->pixels(),detail);
    view->setPan(QPointF());
    // Stop before the 100 ms request debounce: the old detail cannot cover
    // these corners. They must already show the full overview on the GPU.
    view->setZoom(.045);
    QTest::qWait(50);
    auto checkCoverage=[&] {
      const auto image=captureWindow(window_);
      const auto rect=view->imageRect();
      const auto scale=double(image.width())/window_->width();
      for (const auto u : {.1,.9}) for (const auto v : {.1,.9}) {
        const auto p=view->mapToScene(rect.topLeft()+QPointF(rect.width()*u,rect.height()*v))*scale;
        const auto c=image.pixelColor(p.toPoint());
        QVERIFY2(c.red()>180 && c.green()<80 && c.blue()<80,"Overview must cover corners outside the old detail region");
      }
    };
    checkCoverage();
    save("navigation-overview-during-zoom");
    for (int i=0;i<20;++i) {
      view->zoomAt(i%2 ? 1./1.12 : 1.12,view->width()*.4,view->height()*.6);
      view->setPan(QPointF(i%2 ? 35 : -35,i%2 ? 25 : -25));
      QTest::qWait(25);
      checkCoverage();
    }
    QTest::qWait(250);
    QTRY_VERIFY_WITH_TIMEOUT(!session->refining(),20000);
    QVERIFY2(session->error().isEmpty(),qPrintable(session->error()));
    QVERIFY(view->renderError().isEmpty());
    checkCoverage();
    save("navigation-overview-after-zoom");
  }
  void pinnedSampleRepickAndWindowStates() {
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    const auto path = small_ + "/唯一图片.png";
    const auto revision = desktop_->sessionRevision();
    desktop_->openPath(path);
    QTRY_VERIFY(desktop_->sessionRevision() > revision);
    QTRY_VERIFY(session->path() == path && session->available() && !session->busy());
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    view->fit();
    QTRY_VERIFY(view->boundingRect().contains(view->imageRect().center()));
    auto click = [&](QPointF point) {
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                       view->mapToScene(point).toPoint());
    };
    click(view->imageRect().center());
    auto *pane = item("imagePane");
    QVERIFY(pane);
    QVERIFY(pane->property("fixedSample").toBool());
    const auto first = session->pixel();
    click(view->imageRect().center() + QPointF(20, 10));
    QVERIFY2(pane->property("fixedSample").toBool(),
             "Clicking a second pixel must repin, not silently resume hover sampling");
    QVERIFY(session->pixel() != first);
    const auto sample = session->pixel();
    for (int repeat = 0; repeat < 3; ++repeat) {
      window_->showMaximized();
      QTRY_COMPARE(window_->visibility(), QWindow::Maximized);
      QTest::qWait(60);
      QTest::mouseMove(window_, view->mapToScene(view->imageRect().center()).toPoint());
      QCOMPARE(session->pixel(), sample);
      QVERIFY(pane->property("fixedSample").toBool());
      window_->showNormal();
      QTRY_COMPARE(window_->visibility(), QWindow::Windowed);
      window_->resize(repeat % 2 ? QSize(1280, 800) : QSize(1600, 900));
      QTest::qWait(60);
      QCOMPARE(session->pixel(), sample);
      QVERIFY(pane->property("fixedSample").toBool());
    }
    view->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Escape);
    QVERIFY(!pane->property("fixedSample").toBool());
    session->open(fixture_ + "/图片0.png");
    QVERIFY(!session->pixel()["valid"].toBool());
    QTRY_VERIFY(!session->busy());
    QVERIFY(!pane->property("fixedSample").toBool());
    save("pinned-window-states");
  }
  void pixelInspectionUsesContentHeight() {
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("focusMode", false);
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_VERIFY(idle());
    QTRY_VERIFY(session->available() && !session->busy());
    session->sample(0, 0);
    QTRY_VERIFY(item("pixelToggle"));
    auto *toggle = item("pixelToggle");
    toggle->setProperty("checked", true);
    QTRY_VERIFY(item("pixelPanel"));
    auto *panel = item("pixelPanel");
    auto *view = item("imageViewport");
    QVERIFY(toggle && panel && view);
    for (const auto size : {QSize(1600, 900), QSize(1280, 800)}) {
      window_->resize(size);
      toggle->setProperty("checked", false);
      QTest::qWait(80);
      const auto closedHeight = view->height();
      for (int repeat = 0; repeat < 3; ++repeat) {
        toggle->setProperty("checked", true);
        QTRY_VERIFY(panel->isVisible() && panel->implicitHeight() > 60);
        QTest::qWait(80);
        const auto expected = qMin(panel->implicitHeight(), panel->parentItem()->height() * .35);
        QVERIFY2(qAbs(panel->height() - expected) < 1,
                 qPrintable(QString("Pixel panel reserves %1 for %2 content (cap %3)")
                                .arg(panel->height()).arg(panel->implicitHeight()).arg(expected)));
        toggle->setProperty("checked", false);
        QTRY_VERIFY(qAbs(view->height() - closedHeight) < 1);
      }
    }
    save("pixel-content-height-restored");
  }
  void pixelInspectionOverflowAndLanguages() {
    using namespace formaview;
    auto source = ImageSubresource{};
    source.data_window = {0, 0, 2, 2};
    source.display_window = source.data_window;
    for (int i = 0; i < 16; ++i) {
      ImageChannel channel;
      channel.name = i < 4 ? std::array<std::string, 4>{"R", "G", "B", "A"}[i]
                           : "layer" + std::to_string(i) + ".value";
      channel.samples.scalar = ScalarType::Float32;
      channel.samples.element_count = 4;
      const float value = i * .125F;
      channel.samples.bytes.resize(4 * sizeof(value));
      for (int p = 0; p < 4; ++p)
        std::memcpy(channel.samples.bytes.data() + p * sizeof(value), &value, sizeof(value));
      source.channels.push_back(std::move(channel));
    }
    const auto bytes = imaging::encode_professional(source, {});
    const auto path = small_ + "/pixel-sixteen-channels.exr";
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(reinterpret_cast<const char *>(bytes.data()), qint64(bytes.size())), qint64(bytes.size()));
    file.close();
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    QJsonArray measurements;
    for (const auto size : {QSize(1600, 900), QSize(1280, 800)}) {
      window_->resize(size);
      for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
        desktop_->setLanguage(language);
        for (const auto &image : {small_ + "/唯一图片.png", path}) {
          session->open(image);
          QTRY_VERIFY(session->path() == image && !session->busy());
          auto *toggle = item("pixelToggle");
          QVERIFY(toggle);
          toggle->setProperty("checked", true);
          QTRY_VERIFY(item("pixelPanel"));
          auto *panel = item("pixelPanel");
          // Empty readouts reserve channel rows so first hover does not resize the image.
          for (bool valid : {false, true}) {
            session->sample(valid ? 0 : -999, valid ? 0 : -999);
            QCOMPARE(session->pixel()["valid"].toBool(), valid);
            QTest::qWait(80);
            const auto cap = panel->parentItem()->height() * .35;
            QVERIFY(qAbs(panel->height() - qMin(panel->implicitHeight(), cap)) < 1);
            measurements.append(QJsonObject{{"width",window_->width()},{"language",language},{"image",image},
              {"valid",valid},{"panel_height",panel->height()},{"content_height",panel->implicitHeight()},{"cap",cap}});
          }
          if (image == path) {
            QCOMPARE(session->pixel()["source"].toList().size(), 16);
            QVERIFY(panel->implicitHeight() > panel->height());
          }
          auto *copy = item("copyPixelValues");
          QVERIFY(copy);
          copy->forceActiveFocus();
          QTest::qWait(40);
          const auto bottom = copy->mapToItem(panel, QPointF(0, copy->height())).y();
          QVERIFY2(bottom <= panel->height() + 1 && bottom > 0, "Copy button must scroll into view on keyboard focus");
          QTest::keyClick(window_, Qt::Key_Space);
          QCOMPARE(QGuiApplication::clipboard()->text(), session->pixelReport());
          save("pixel-" + QString::number(size.width()) + "-" + language + (image == path ? "-overflow" : "-compact"));
          toggle->setProperty("checked", false);
        }
      }
    }
    desktop_->setLanguage("zh-CN");
    evidence_["pixel_content_geometry"] = measurements;
  }
  void pixelInspectionMouseAndKeyboard() {
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_VERIFY_WITH_TIMEOUT(session->available() && !session->busy(), 10000);
    auto *toggle = item("pixelToggle");
    QVERIFY(toggle);
    toggle->setProperty("checked", false);
    QTest::qWait(80);
    const auto centre = toggle->mapToScene({toggle->width()/2, toggle->height()/2});
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, centre.toPoint());
    QTRY_VERIFY(toggle->property("checked").toBool());
    auto panel = [&]() -> QQuickItem * {
      for (auto *candidate : window_->findChildren<QQuickItem *>())
        if (QString(candidate->metaObject()->className()).startsWith("PixelPanel_") && candidate->isVisible()) return candidate;
      return nullptr;
    };
    QTRY_VERIFY(panel() && panel()->height() > 60 && panel()->width() > 100);
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    QTest::qWait(60);
    const auto samplePoint = view->mapToScene({view->width()/2, view->height()/2});
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, samplePoint.toPoint());
    QTRY_VERIFY(session->pixel()["valid"].toBool());
    QVERIFY(!session->pixel()["source"].toList().isEmpty());
    QVERIFY(!session->pixelReport().isEmpty());
    QTest::qWait(60);
    QVERIFY(view->height() > 0);
    QVERIFY(qAbs(panel()->height() - qMin(panel()->implicitHeight(), panel()->parentItem()->height() * .35)) < 1);
    save("pixel-click-expanded");
    toggle->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Space);
    QTRY_VERIFY(!toggle->property("checked").toBool());
    QTRY_VERIFY(!panel());
    QTest::keyClick(window_, Qt::Key_Space);
    QTRY_VERIFY(panel() && panel()->height() > 60);
    toggle->setProperty("checked", false);
  }
  void imageRegionSampling() {
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    window_->resize(1440, 900);
    // Width forces the large-image path while keeping the fixture small.
    for (int width : {32, 4097}) {
      QImage image(width, 32, QImage::Format_RGBA8888);
      for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < width; ++x)
          image.setPixelColor(x, y, QColor((x + y * 2) % 251, 60, 100, 123));
      const auto path = small_ + "/sample-region-" + QString::number(width) + ".png";
      QVERIFY(image.save(path));
      desktop_->openPath(path);
      QTRY_VERIFY(session->available() && session->path() == path && !session->busy());
      QTRY_VERIFY(item("pixelToggle"));
      item("pixelToggle")->setProperty("checked", true);
      auto *view = qobject_cast<ImageView *>(item("imageViewport"));
      QVERIFY(view);
      QTRY_VERIFY(!session->refining() && view->imageRect().isValid());
      QTest::mouseClick(window_, Qt::LeftButton, {}, view->mapToScene(view->imageRect().center()).toPoint());
      QTRY_VERIFY(session->samplePinned() && session->pixel()["valid"].toBool());
      for (int size : {3, 5, 1}) {
        auto *button = item(("pixelSampleSize" + QByteArray::number(size)).constData());
        QVERIFY(button && button->isVisible());
        QTest::mouseClick(window_, Qt::LeftButton, {}, button->mapToScene(button->boundingRect().center()).toPoint());
        QTRY_COMPARE(session->sampleSize(), size);
        QTRY_VERIFY(session->pixel()["valid"].toBool());
        QVERIFY(session->samplePinned());
        if (size == 1) {
          QVERIFY(!session->pixel().contains("region"));
          continue;
        }
        for (const auto point : {QPoint(0,0), QPoint(width / 2,12), QPoint(width - 1,31)}) {
          session->sample(point.x(), point.y());
          QTRY_VERIFY(session->pixel()["valid"].toBool());
          const auto region = session->pixel()["region"].toMap();
          const auto expected = QRect(point - QPoint(size/2,size/2), QSize(size,size)).intersected(image.rect());
          QCOMPARE(region["x"].toInt(), expected.x());
          QCOMPARE(region["y"].toInt(), expected.y());
          QCOMPARE(region["width"].toInt(), expected.width());
          QCOMPARE(region["height"].toInt(), expected.height());
          const auto red = region["channels"].toList().front().toMap();
          QCOMPARE(red["name"].toString(), QString("R"));
          const auto raw = red["raw"].toMap();
          int sum = 0;
          for (int y = expected.top(); y <= expected.bottom(); ++y)
            for (int x = expected.left(); x <= expected.right(); ++x)
              sum += image.pixelColor(x,y).red();
          const int count = expected.width() * expected.height();
          QCOMPARE(raw["finite_count"].toInt(), count);
          QVERIFY(qAbs(raw["mean"].toDouble() - double(sum) / count) < 1e-9);
          auto *readout = item("pixelRegionStats");
          QVERIFY(readout && readout->property("value").toString().contains("R:"));
          if (width == 32 && size == 5 && point.x() == width / 2)
            save("pixel-region-5x5");
          QVERIFY(QJsonDocument::fromJson(session->pixelReport().toUtf8()).object()["region"].isObject());
        }
      }
      item("pixelToggle")->setProperty("checked", false);
    }
    // Two 4x4 frames, red then green, check which frame the clipboard identifies.
    QFile gif(small_ + "/sample-region.gif");
    QVERIFY(gif.open(QIODevice::WriteOnly));
    const auto bytes = QByteArray::fromBase64(
        "R0lGODlhBAAEAIEAAP8AAAD/AAAAAAAAACH/C05FVFNDQVBFMi4wAwEAAAAh+QQAUAAAACwAAAAABAAEAAAICQABCBxIsCCAgAAh"
        "+QQBUAABACwAAAAABAAEAIEA/wAAAAAAAAAAAAAICQABCBxIsCCAgAA7");
    QCOMPARE(gif.write(bytes), bytes.size());
    gif.close();
    desktop_->openPath(gif.fileName());
    QTRY_VERIFY(session->path() == gif.fileName() && session->animated());
    session->stepFrame(1);
    QTRY_COMPARE(session->frame(), 1);
    session->setSampleSize(3);
    session->sample(1, 1);
    QTRY_VERIFY(session->pixel()["valid"].toBool());
    const auto report = QJsonDocument::fromJson(session->pixelReport().toUtf8()).object();
    QCOMPARE(report["subresource"].toInt(), 1);
    const auto channels = report["region"].toObject()["channels"].toArray();
    QCOMPARE(channels.at(1).toObject()["name"].toString(), QString("G"));
    QCOMPARE(channels.at(1).toObject()["raw"].toObject()["mean"].toDouble(), 255.0);
    session->setSampleSize(1);
  }
  void imagePrecisionAndViewport() {
    using namespace formaview;
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    auto source = ImageSubresource{};
    source.data_window = {-3, 7, 16, 8};
    source.display_window = {-10, -5, 32, 32};
    const std::array<float, 4> values{.125F, .25F, 2.F, .5F};
    for (std::size_t c = 0; c < 4; ++c) {
      ImageChannel channel;
      channel.name = std::array<std::string, 4>{"R", "G", "B", "A"}[c];
      channel.samples.scalar = ScalarType::Float32;
      channel.samples.element_count = 128;
      channel.samples.bytes.resize(128 * sizeof(float));
      for (std::size_t p = 0; p < 128; ++p)
        std::memcpy(channel.samples.bytes.data() + p * 4, &values[c], 4);
      source.channels.push_back(std::move(channel));
    }
    const auto bytes = imaging::encode_professional(source, {});
    const auto path = small_ + "/显示精度.exr";
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(reinterpret_cast<const char *>(bytes.data()),
                        static_cast<qint64>(bytes.size())),
             static_cast<qint64>(bytes.size()));
    file.close();
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("focusMode", false);
    window_->resize(1600, 900);
    desktop_->openPath(path);
    QTRY_VERIFY_WITH_TIMEOUT(session->available() && session->path() == path &&
                                 !session->busy(),
                             10000);
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    QCOMPARE(view->session(), session);
    QCOMPARE(session->info()["dataWindow"].toMap()["x"].toLongLong(), -3LL);
    session->setSampleSize(5);
    session->sample(-3, 7);
    const auto corner = session->pixel().value("region").toMap();
    QCOMPARE(corner["x"].toInt(), -3);
    QCOMPARE(corner["y"].toInt(), 7);
    QCOMPARE(corner["width"].toInt(), 3);
    QCOMPARE(corner["height"].toInt(), 3);
    session->setSampleSize(1);
    session->sample(-3, 7);
    QVERIFY(session->pixel()["valid"].toBool());
    const auto sourceRows = session->pixel()["source"].toList();
    QCOMPARE(sourceRows.size(), 4);
    session->setting("colour", true);
    session->setting("srgb", true);
    session->setting("exposure", 1.);
    session->setting("composite", false);
    session->setting("alpha", 2);
    auto *exposure = item("imageExposure");
    QVERIFY(exposure);
    auto *exposureInput =
        qvariant_cast<QQuickItem *>(exposure->property("contentItem"));
    QVERIFY(exposureInput);
    exposureInput->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
    QInputMethodEvent exposureCommit;
    exposureCommit.setCommitString("0.75");
    QCoreApplication::sendEvent(exposureInput, &exposureCommit);
    QTest::keyClick(window_, Qt::Key_Return);
    QTRY_COMPARE(session->display()["exposure"].toDouble(), .75);
    session->setting("exposure", 1.);
    auto displayed = session->pixel()["display"].toList();
    QVERIFY(std::abs(displayed[0].toString().toDouble() - .53709873048) < 1e-9);
    QVERIFY(std::abs(displayed[1].toString().toDouble() - .73535698305) < 1e-9);
    QVERIFY(std::abs(displayed[2].toString().toDouble() - 1.82479629528) <
            1e-9);
    QCOMPARE(displayed[3].toString(), QString("0.5"));
    const auto position =
        view->mapToScene(QPointF(view->width() / 2, view->height() / 2));
    auto centrePixel = [&] {
      const auto frame = captureWindow(window_);
      const auto dpr = frame.devicePixelRatio();
      return frame.pixelColor(qRound(position.x() * dpr),
                              qRound(position.y() * dpr));
    };
    QTRY_VERIFY(std::abs(centrePixel().red() - 137) <= 2);
    QVERIFY(std::abs(centrePixel().green() - 188) <= 2);
    QCOMPARE(centrePixel().blue(), 255);
    session->setting("alpha", 3);
    session->setting("composite", true);
    // Composite exposed linear RGB before OETF/SDR clipping. Either checker
    // square yields red 144..149 and saturated blue; clipping before blending
    // incorrectly dims the HDR blue channel.
    QTRY_VERIFY(centrePixel().red() >= 144 && centrePixel().red() <= 149);
    QCOMPARE(centrePixel().blue(), 255);
    session->setting("background", 1);
    QTRY_VERIFY(std::abs(centrePixel().red() - 137) <= 2);
    session->setting("background", 2);
    QTRY_VERIFY(std::abs(centrePixel().red() - 225) <= 2);
    session->setting("background", 0);
    QVERIFY(view->renderError().isEmpty());
    session->setting("alpha", 2);
    session->setting("composite", false);
    view->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_A);
    QCOMPARE(session->display()["channel"].toInt(), 3);
    QTRY_VERIFY(std::abs(centrePixel().red() - 128) <= 2);
    QCOMPARE(centrePixel().red(), centrePixel().green());
    QVERIFY2(view->hasActiveFocus(),
             qPrintable(QString("Viewport focus moved to %1 (%2)")
                            .arg(window_->activeFocusItem() ? window_->activeFocusItem()->objectName() : "null",
                                 window_->activeFocusItem() ? window_->activeFocusItem()->metaObject()->className() : "null")));
    QTest::keyClick(window_, Qt::Key_C);
    QCOMPARE(session->display()["channel"].toInt(), -1);
    view->actual();
    QVERIFY(std::abs(view->zoom() * window_->effectiveDevicePixelRatio() - 1) <
            1e-9);
    QCOMPARE(view->pixelScale(), 1.);
    session->setting("tiled", true);
    const auto rect = view->imageRect();
    view->pick(rect.x() - view->zoom() * .5, rect.y() - view->zoom() * .5);
    QCOMPARE(session->pixel()["tileX"].toInt(), -1);
    QCOMPARE(session->pixel()["tileY"].toInt(), -1);
    QCOMPARE(session->pixel()["x"].toInt(), 12);
    QCOMPARE(session->pixel()["y"].toInt(), 14);
    session->setting("tiled", false);
    session->sample(-4, 7);
    QVERIFY(!session->pixel()["valid"].toBool());
    view->fit();
    auto *toggle = item("pixelToggle");
    QVERIFY(toggle);
    toggle->setProperty("checked", true);
    session->sample(-3, 7);
    for (const auto &language :
         {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language);
      QTest::qWait(80);
      save("image-float-" + language);
    }
    desktop_->setLanguage("zh-CN");
    session->open(small_ + "/missing.exr");
    QTRY_VERIFY(!session->busy());
    QVERIFY(!session->error().isEmpty());
    QCOMPARE(session->path(), path);
    session->sample(-3, 7);
    QVERIFY(!session->pixel()["valid"].toBool());
    // Two-channel DDS must not fabricate blue or source alpha.
    source.channels.resize(2);
    source.data_window = {0, 0, 16, 8};
    source.display_window = source.data_window;
    imaging::ProfessionalEncodeOptions options;
    options.target = imaging::ProfessionalTarget::Dds;
    options.dds_format = 83;
    options.allow_lossy = true;
    options.alpha = AlphaMode::Absent;
    const auto dds = imaging::encode_professional(source, options);
    const auto ddsPath = small_ + "/two-channel.dds";
    QFile ddsFile(ddsPath);
    QVERIFY(ddsFile.open(QIODevice::WriteOnly));
    QCOMPARE(ddsFile.write(reinterpret_cast<const char *>(dds.data()),
                           static_cast<qint64>(dds.size())),
             static_cast<qint64>(dds.size()));
    ddsFile.close();
    session->open(ddsPath);
    QTRY_VERIFY(!session->busy());
    QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
    QCOMPARE(session->channels().size(), 2);
    QCOMPARE(session->display()["channel"].toInt(), 0);
    for (const auto *name :
         {"imageChannel0", "imageChannel3", "imageChannel4"}) {
      const auto controls = visualItems(window_->contentItem(), name);
      QVERIFY2(controls.size() == 1, name);
      QVERIFY(!controls.front()->isEnabled());
      QVERIFY(!controls.front()->property("primary").toBool());
    }
    const auto redButton = visualItems(window_->contentItem(), "imageChannel1").value(0);
    QVERIFY(redButton && redButton->property("primary").toBool());
    session->sample(0, 0);
    QCOMPARE(session->pixel()["display"].toList()[3].toString(), QString("1"));
    save("image-bc5");
    desktop_->clearAsset();
    QTRY_VERIFY(!item("imageViewport"));
    QVERIFY(!session->available());
  }
  void channelSelectionHighlight() {
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_VERIFY(item("imageViewport") && session->available());
    const auto button = [&](int i) {
      return visualItems(window_->contentItem(), "imageChannel" + QByteArray::number(i)).value(0);
    };
    QTRY_VERIFY(button(0) && button(0)->property("primary").toBool());
    QVERIFY(button(2) && button(3));
    QTest::mouseClick(window_, Qt::LeftButton, {}, button(2)->mapToScene(button(2)->boundingRect().center()).toPoint());
    QTRY_COMPARE(session->display().value("channel").toInt(), 1);
    QTest::mouseMove(window_, button(3)->mapToScene(button(3)->boundingRect().center()).toPoint());
    QVERIFY(button(2)->property("primary").toBool());
    QVERIFY(!button(3)->property("primary").toBool());
    QTest::keyClick(window_, Qt::Key_B);
    QTRY_VERIFY(button(3)->property("primary").toBool());
    QVERIFY(!button(2)->property("primary").toBool());
    desktop_->openPath(fixture_ + "/图片0.png");
    QTRY_COMPARE(session->path(), fixture_ + "/图片0.png");
    QTRY_VERIFY(button(session->display().value("channel").toInt() + 1)->property("primary").toBool());
  }

  void imageCacheInvalidation() {
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    const auto path = small_ + "/cache.bmp";
    QImage image(32, 32, QImage::Format_RGB888);
    image.fill(Qt::red);
    QVERIFY(image.save(path));
    const QFileInfo before(path);
    const auto modified = before.lastModified();
    const auto size = before.size();
    session->open(path);
    QTRY_VERIFY(!session->busy());
    QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
    const auto old = session->pixels();
    const auto digest = session->info().value("sha256").toString();
    QCOMPARE(digest.size(), 64);
    session->open(path);
    QTRY_VERIFY(!session->busy());
    QCOMPARE(session->pixels(), old);
#ifdef Q_OS_WIN
    {
      const auto writer =
          CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                      OPEN_EXISTING, 0, nullptr);
      QVERIFY(writer != INVALID_HANDLE_VALUE);
      const auto closeWriter = qScopeGuard([writer] { CloseHandle(writer); });
      session->open(path);
      QTRY_VERIFY(!session->busy());
      QVERIFY(!session->error().isEmpty());
      // Even a matching cache key cannot bless an input currently being edited.
      QCOMPARE(session->pixels(), old);
      session->sample(0, 0);
      QVERIFY(!session->pixel().value("valid").toBool());
    }
#endif
    image.fill(Qt::green);
    QVERIFY(image.save(path));
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadWrite));
    QVERIFY(file.setFileTime(modified, QFileDevice::FileModificationTime));
    file.close();
    QCOMPARE(QFileInfo(path).size(), size);
    QCOMPARE(QFileInfo(path).lastModified(), modified);
    session->open(path);
    QTRY_VERIFY(!session->busy());
    QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
    QVERIFY(session->pixels() != old);
    QVERIFY(session->info().value("sha256").toString() != digest);
    session->sample(0, 0);
    const auto report =
        QJsonDocument::fromJson(session->pixelReport().toUtf8()).object();
    QCOMPARE(report["path"].toString(), path);
    QCOMPARE(report["sha256"].toString(),
             session->info().value("sha256").toString());
    QCOMPARE(report["display"].toArray()[1].toString(), QString("1"));
    const std::weak_ptr<const ImagePixels> released = session->pixels();
    for (int i = 0; i < 12; ++i)
      session->clear();
    QTRY_VERIFY(released.expired());
  }
  void imageFormatMatrix() {
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    const auto directory = root_ + "/fixtures/conversion";
    QFile png(directory + "/source.png");
    QVERIFY(png.open(QIODevice::ReadOnly));
    const auto payload = png.readAll();
    QByteArray secondPayload;
    QBuffer secondBuffer(&secondPayload);
    QVERIFY(secondBuffer.open(QIODevice::WriteOnly));
    QImage secondIcon(4, 4, QImage::Format_RGB32);
    secondIcon.fill(Qt::red);
    QVERIFY(secondIcon.save(&secondBuffer, "PNG"));
    QFile ico(directory + "/converted.ico");
    QVERIFY(ico.open(QIODevice::WriteOnly));
    QDataStream stream(&ico);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream << quint16(0) << quint16(1) << quint16(2) << quint8(8) << quint8(8)
           << quint8(0) << quint8(0) << quint16(1) << quint16(32)
           << quint32(payload.size()) << quint32(38);
    stream << quint8(4) << quint8(4) << quint8(0) << quint8(0) << quint16(1)
           << quint16(24) << quint32(secondPayload.size())
           << quint32(38 + payload.size());
    QCOMPARE(ico.write(payload), payload.size());
    QCOMPARE(ico.write(secondPayload), secondPayload.size());
    ico.close();
    QFile gif(directory + "/converted.gif");
    QVERIFY(gif.open(QIODevice::WriteOnly));
    const auto gifBytes =
        QByteArray::fromHex("474946383961010001008000002060a000000021f904010000"
                            "01002c00000000010001000002024401003b");
    QCOMPARE(gif.write(gifBytes), gifBytes.size());
    gif.close();
    QJsonArray formats;
    for (const auto *extension : {"png", "jpeg", "bmp", "tga", "tiff", "webp",
                                  "dds", "hdr", "exr", "gif", "ico"}) {
      const auto path = directory + "/converted." + extension;
      desktop_->openPath(path);
      QTRY_VERIFY_WITH_TIMEOUT(session->available() && !session->busy() &&
                                   session->path() == path,
                               10000);
      QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
      session->sample(0, 0);
      QVERIFY(session->pixel()["valid"].toBool());
      const auto channels = session->pixel()["source"].toList();
      for (int component = 0; component < 3; ++component) {
        const auto name = QStringList{"R", "G", "B"}[component];
        const auto found =
            std::find_if(channels.begin(), channels.end(), [&](const auto &v) {
              return v.toMap()["name"].toString() == name;
            });
        QVERIFY(found != channels.end());
        const auto sample = found->toMap()["interpreted"].toString().toDouble();
        QVERIFY2(std::abs(sample - (32 + component * 64) / 255.) < .025,
                 extension);
      }
      session->setting("channel", -1);
      session->setting("colour", false);
      session->setting("composite", false);
      auto *view = qobject_cast<ImageView *>(item("imageViewport"));
      QVERIFY(view);
      const auto point =
          view->mapToScene({view->width() / 2, view->height() / 2});
      const auto frame = captureWindow(window_);
      const auto colour =
          frame.pixelColor(qRound(point.x() * frame.devicePixelRatio()),
                           qRound(point.y() * frame.devicePixelRatio()));
      QVERIFY2(std::abs(colour.red() - 32) <= 6 &&
                   std::abs(colour.green() - 96) <= 6 &&
                   std::abs(colour.blue() - 160) <= 6,
               extension);
      QVERIFY(view->renderError().isEmpty());
      formats.append(extension);
      if (QString(extension) == "ico" || QString(extension) == "gif")
        save(QString("image-format-") + extension);
    }
    evidence_["image_gui_read_formats"] = formats;
    QCOMPARE(session->subresourceCount(), 2);
    auto *iconEntries = item("imageSubresource");
    QVERIFY(iconEntries);
    iconEntries->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Down);
    QTRY_VERIFY(!session->busy() && session->selected() == 1);
    QCOMPARE(session->info()["dataWindow"].toMap()["width"].toInt(), 4);
    QCOMPARE(session->info()["metadata"]
                 .toMap()["entry.1.directory_bits_per_pixel"]
                 .toString(),
             QString("24"));
    session->sample(0, 0);
    QCOMPARE(session->pixel()["display"].toList()[0].toString(), QString("1"));
    save("image-ico-second-entry");
    QTest::keyClick(window_, Qt::Key_Up);
    QTRY_VERIFY(!session->busy() && session->selected() == 0);
    QCOMPARE(session->info()["dataWindow"].toMap()["width"].toInt(), 8);
    QImage quadrants(2, 2, QImage::Format_RGB32);
    quadrants.setPixelColor(0, 0, Qt::red);
    quadrants.setPixelColor(1, 0, Qt::green);
    quadrants.setPixelColor(0, 1, Qt::blue);
    quadrants.setPixelColor(1, 1, Qt::white);
    const auto asymmetric = directory + "/orientation.png";
    QVERIFY(quadrants.save(asymmetric));
    desktop_->openPath(asymmetric);
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->path() == asymmetric,
                             10000);
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    const auto rectangle = view->imageRect();
    const auto frame = captureWindow(window_);
    for (int y = 0; y < 2; ++y)
      for (int x = 0; x < 2; ++x) {
        const QPointF local(rectangle.x() + (x + .5) * view->zoom(),
                            rectangle.y() + (y + .5) * view->zoom());
        const auto point = view->mapToScene(local) * frame.devicePixelRatio();
        QCOMPARE(frame.pixelColor(qFloor(point.x()), qFloor(point.y())),
                 quadrants.pixelColor(x, y));
        view->pick(local.x(), local.y());
        QCOMPARE(session->pixel()["x"].toInt(), x);
        QCOMPARE(session->pixel()["y"].toInt(), y);
      }
    save("image-orientation");
    view->setZoom(view->zoom() / 4);
    session->setting("tiled", true);
    const auto tileRect = view->imageRect();
    const QPointF negativeTile(tileRect.x() - view->zoom() / 2,
                               tileRect.y() - view->zoom() / 2);
    view->pick(negativeTile.x(), negativeTile.y());
    QCOMPARE(session->pixel()["tileX"].toInt(), -1);
    QCOMPARE(session->pixel()["tileY"].toInt(), -1);
    QCOMPARE(session->pixel()["x"].toInt(), 1);
    QCOMPARE(session->pixel()["y"].toInt(), 1);
    const auto tiledFrame = captureWindow(window_);
    const auto tilePoint =
        view->mapToScene(negativeTile) * tiledFrame.devicePixelRatio();
    QCOMPARE(
        tiledFrame.pixelColor(qFloor(tilePoint.x()), qFloor(tilePoint.y())),
        QColor(Qt::white));
    session->setting("tiled", false);
    desktop_->clearAsset();
  }
  void imageStructuresAndLayers() {
    using namespace formaview;
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    desktop_->openPath(root_ + "/fixtures/image/subresources-0.dds");
    QTRY_VERIFY_WITH_TIMEOUT(
        session->available() && !session->busy() &&
            session->path() == root_ + "/fixtures/image/subresources-0.dds",
        10000);
    QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
    QCOMPARE(session->dimensions()["array"].toList().size(), 2);
    QCOMPARE(session->dimensions()["face"].toList().size(), 6);
    QCOMPARE(session->dimensions()["mip"].toList().size(), 4);
    session->selectDimension("array", 1);
    QTRY_VERIFY(!session->busy());
    session->selectDimension("face", 5);
    QTRY_VERIFY(!session->busy());
    session->selectDimension("mip", 2);
    QTRY_VERIFY(!session->busy());
    auto current = session->dimensions()["current"].toMap();
    QCOMPARE(current["array"].toInt(), 1);
    QCOMPARE(current["face"].toInt(), 5);
    QCOMPARE(current["mip"].toInt(), 2);
    session->sample(0, 0);
    QCOMPARE(session->pixel()["source"]
                 .toList()[0]
                 .toMap()["source"]
                 .toString()
                 .toDouble(),
             session->selected() + .25);
    save("image-dds-cube-array");
    session->open(root_ + "/fixtures/image/subresources-1.dds");
    QTRY_VERIFY(!session->busy());
    QCOMPARE(session->dimensions()["slice"].toList().size(), 4);
    session->selectDimension("slice", 3);
    QTRY_VERIFY(!session->busy());
    session->selectDimension("mip", 2);
    QTRY_VERIFY(!session->busy());
    current = session->dimensions()["current"].toMap();
    QCOMPARE(current["mip"].toInt(), 2);
    QCOMPARE(current["slice"].toInt(), 0);
    QCOMPARE(session->dimensions()["slice"].toList().size(), 1);
    save("image-dds-volume");
    const auto multipart = root_ + "/fixtures/image/multipart.exr";
    desktop_->openPath(multipart);
    QTRY_VERIFY(session->available() && !session->busy() &&
                session->path() == multipart);
    QCOMPARE(session->subresourceCount(), 2);
    auto *parts = item("imageSubresource");
    QVERIFY(parts);
    parts->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Down);
    QTRY_VERIFY(!session->busy() && session->selected() == 1);
    QCOMPARE(session->subresources()[1].toMap()["name"].toString(),
             QString("depth"));
    session->sample(1, 0);
    QVERIFY(session->pixel()["valid"].toBool());
    QCOMPARE(session->pixel()["source"].toList()[0].toMap()["name"].toString(),
             QString("Z"));
    QCOMPARE(
        session->pixel()["source"].toList()[0].toMap()["source"].toString(),
        QString("7.5"));
    save("image-exr-selected-part");
    ImageSubresource source;
    source.data_window = source.display_window = {0, 0, 1, 1};
    for (const auto &[name, value] :
         std::array<std::pair<const char *, float>, 7>{{{"beauty.R", .125F},
                                                        {"beauty.G", .25F},
                                                        {"beauty.B", .5F},
                                                        {"beauty.A", .75F},
                                                        {"utility.Z", 1.5F},
                                                        {"mono.Y", .25F},
                                                        {"mono.A", .5F}}}) {
      ImageChannel channel;
      channel.name = name;
      channel.samples.scalar = ScalarType::Float32;
      channel.samples.element_count = 1;
      channel.samples.bytes.resize(sizeof(value));
      std::memcpy(channel.samples.bytes.data(), &value, sizeof(value));
      source.channels.push_back(std::move(channel));
    }
    const auto bytes = imaging::encode_professional(source, {});
    const auto path = small_ + "/actual-layers.exr";
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(reinterpret_cast<const char *>(bytes.data()),
                        static_cast<qint64>(bytes.size())),
             static_cast<qint64>(bytes.size()));
    file.close();
    session->open(path);
    QTRY_VERIFY(!session->busy());
    QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
    QCOMPARE(session->info()["layers"].toStringList(),
             QStringList({"beauty", "mono", "utility"}));
    QCOMPARE(session->info()["mapping"].toList()[0].toString(),
             QString("beauty.R"));
    QCOMPARE(session->display()["channel"].toInt(), -1);
    session->setting("colour", true);
    session->setting("exposure", .5);
    session->selectLayer("utility");
    QTRY_VERIFY(!session->busy());
    QCOMPARE(session->info()["mapping"].toList()[0].toString(),
             QString("utility.Z"));
    QCOMPARE(session->display()["exposure"].toDouble(), .5);
    session->sample(0, 0);
    QCOMPARE(session->pixel()["display"].toList()[0].toString(),
             QString("1.5"));
    session->selectLayer("mono");
    QTRY_VERIFY(!session->busy());
    QCOMPARE(session->info()["mapping"].toStringList(),
             QStringList({"mono.Y", "mono.Y", "mono.Y", "mono.A"}));
    session->selectLayer("beauty");
    QTRY_VERIFY(!session->busy());
    QCOMPARE(session->info()["mapping"].toList()[3].toString(),
             QString("beauty.A"));
    session->setting("channel", -1);
    for (const auto &language :
         {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language);
      QTest::qWait(60);
      save("image-exr-layers-" + language);
    }
    desktop_->setLanguage("zh-CN");
    desktop_->clearAsset();
  }
  void imageApprovedOutputsAndSelectedSemantics() {
    try {
    const auto fixtures =
        requireFixture("FORMAVIEW_TEST_BOUNDARY_FIXTURES");
    if (fixtures.isEmpty())
      QSKIP("Set external independently generated boundary fixtures to run "
            "this regression");
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    ImageJobs service;
    const auto output = root_ + "/gui-boundary-output";
    QVERIFY(QDir().mkpath(output));
    const QVariantMap scope{{"input_roots", QStringList{fixtures}},
                            {"output_roots", QStringList{output}},
                            {"allow_overwrite", false}};
    QJsonArray pixels, records;
    for (const auto &format : {QString("tiff"), QString("ico")}) {
      const auto source = fixtures + "/mixed." + format;
      desktop_->openPath(source);
      QTRY_VERIFY_WITH_TIMEOUT(session->available() && !session->busy() &&
                                   session->path() == source,
                               10000);
      for (int page = 0; page < 2; ++page) {
        session->selectSubresource(page);
        QTRY_VERIFY(!session->busy() && session->selected() == page);
        const auto alpha = page == 0          ? "straight"
                           : format == "tiff" ? "premultiplied"
                                              : "absent";
        QCOMPARE(session->info()["alpha"].toInt(), page == 0          ? 2
                                                   : format == "tiff" ? 3
                                                                      : 1);
        QCOMPARE(session->info()["containerAlpha"].toInt(), 0);
        QCOMPARE(!session->info()["iccProfileSha256"].toString().isEmpty(),
                 page == 0);
        const auto target = format == "tiff" ? "tiff" : "png";
        const auto filename = format + QString::number(page) + "." + target;
        QFile occupied(output + '/' + filename);
        QVERIFY(occupied.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QCOMPARE(occupied.write("external-owner"), 14LL);
        occupied.close();
        service.preflight({source}, scope,
                          {{"target", target}, {"subresource", page}}, filename,
                          "rename");
        QTRY_VERIFY_WITH_TIMEOUT(!service.busy() && !service.plan().isEmpty() &&
                                     service.plan().value("state") !=
                                         "planning",
                                 15000);
        QVERIFY2(service.plan().value("state") == "ready",
                 qPrintable(service.error()));
        const auto entry = service.plan()["items"].toList()[0].toMap();
        QCOMPARE(entry["request"]
                     .toMap()["options"]
                     .toMap()["source_alpha"]
                     .toString(),
                 QString(alpha));
        const auto selected = entry["preflight"].toMap()["output"].toString();
        QCOMPARE(QFileInfo(selected).fileName(),
                 format + QString::number(page) + " (1)." + target);
        QVERIFY(!QFile::exists(selected));
        records.append(QJsonObject::fromVariantMap(service.plan()));
        service.submit(true);
        QTRY_VERIFY_WITH_TIMEOUT(
            !service.busy() && service.job()["state"] == "succeeded", 15000);
        const auto result =
            service.job()["items"].toList()[0].toMap()["result"].toMap();
        QCOMPARE(result["committed_output"].toString(), selected);
        QVERIFY(occupied.open(QIODevice::ReadOnly));
        QCOMPARE(occupied.readAll(), QByteArray("external-owner"));
        QJsonObject check{{"path", selected},
                          {"sha256", result["output_sha256"].toString()},
                          {"icc", page == 0}};
        if (format == "tiff") {
          check["alpha_tag"] = page == 0 ? 2 : 1;
          check["value"] = page == 0 ? 128 : 64;
        } else {
          check["pixel"] =
              page == 0 ? QJsonArray{120, 30, 20, 128} : QJsonArray{4, 6, 8};
        }
        pixels.append(check);
        save("image-boundary-" + format + QString::number(page));
      }
    }
    QFile manifest(root_ + "/gui-boundary-pixels.json");
    QVERIFY(manifest.open(QIODevice::WriteOnly));
    manifest.write(QJsonDocument(pixels).toJson());
    QFile plans(root_ + "/gui-boundary-plans.json");
    QVERIFY(plans.open(QIODevice::WriteOnly));
    plans.write(QJsonDocument(records).toJson());
    desktop_->clearAsset();
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void generalSettingsDraftAndNavigation() {
    auto *workspace = item("workspace");
    auto *settings = window_->findChild<QObject *>("mcpSettingsDialog");
    QVERIFY(workspace && settings);
    const auto preferences = desktop_->preferences();
    const auto language = desktop_->language();
    const auto restore = qScopeGuard([&] {
      workspace->setProperty("settingsVisible", false);
      for (const auto &key : {"density", "restoreLayout", "defaultFilesVisible", "inspectorMode", "reuseVideoWindow"})
        desktop_->preference(key, preferences.value(key));
      desktop_->setLanguage(language);
      window_->resize(1600, 900);
    });
    desktop_->preference("density", "standard");
    auto click = [&](const char *name) {
      auto *control = item(name);
      QVERIFY(control && control->isEnabled());
      control->forceActiveFocus(Qt::TabFocusReason);
      QTest::qWait(80);
      const auto point = control->mapToScene({control->width()/2, control->height()/2});
      QVERIFY(QRectF(0,0,window_->width(),window_->height()).contains(point));
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, point.toPoint());
      QTest::qWait(40);
    };
    QVERIFY(QMetaObject::invokeMethod(settings, "open", Q_ARG(QVariant, "general")));
    QTRY_VERIFY(item("settingsDensityCompact"));
    QVERIFY(!settings->property("dirty").toBool());
    click("nav-preview");
    QTRY_VERIFY(item("settingsReuseVideoWindow"));
    QVERIFY(item("settingsReuseVideoWindow")->property("checked").toBool());
    click("settingsReuseVideoWindow");
    click("nav-general");
    QVERIFY(desktop_->preferences().value("reuseVideoWindow").toBool());
    click("settingsDensityCompact");
    QVERIFY(settings->property("dirty").toBool());
    QCOMPARE(desktop_->preferences().value("density").toString(), QString("standard"));
    click("nav-cache");
    QCOMPARE(settings->property("section").toString(), QString("cache"));
    QVERIFY(settings->property("dirty").toBool());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(item("keepEditingSettings"));
    click("keepEditingSettings");
    QVERIFY(settings->property("visible").toBool());
    click("nav-general");
    click("saveGeneralSettings");
    QVERIFY(!desktop_->preferences().value("reuseVideoWindow").toBool());
    QCOMPARE(QSettings{}.value("explorer/reuseVideoWindow").toBool(), false);
    QVERIFY(desktop_->preferences().value("reuseImageWindow").toBool());
    QVERIFY(desktop_->preferences().value("reuseModelWindow").toBool());
    QCOMPARE(desktop_->preferences().value("density").toString(), QString("compact"));
    QVERIFY(!settings->property("dirty").toBool());
    click("settingsDensityStandard");
    click("nav-preview");
    click("settingsReuseVideoWindow");
    click("discardGeneralSettings");
    QVERIFY(!item("settingsReuseVideoWindow")->property("checked").toBool());
    QCOMPARE(desktop_->preferences().value("density").toString(), QString("compact"));
    click("nav-general");
    QVERIFY(item("settingsDensityCompact")->property("checked").toBool());
    click("settingsDensityStandard");
    click("saveGeneralSettings");
    for (const auto size : {QSize(1600,900), QSize(1280,800)}) {
      window_->resize(size);
      for (const auto &locale : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
        desktop_->setLanguage(locale);
        QVERIFY(QMetaObject::invokeMethod(settings, "close"));
        QVERIFY(QMetaObject::invokeMethod(settings, "open", Q_ARG(QVariant, "general")));
        QTest::qWait(100);
        save("cc-general-" + QString::number(size.width()) + "-" + locale);
        QVERIFY(item("saveGeneralSettings"));
        const auto footer = item("saveGeneralSettings");
        QVERIFY(footer->mapToScene({footer->width(),footer->height()}).y() < size.height() - 40);
      }
    }
    click("settingsDensityCompact");
    // Closing the application must keep a dirty draft available for review.
    QVERIFY(!window_->close());
    QTRY_VERIFY(item("keepEditingSettings"));
    click("keepEditingSettings");
    QTest::keyClick(window_, Qt::Key_L, Qt::ControlModifier);
    QTRY_VERIFY(item("discardAndLeaveSettings"));
    click("discardAndLeaveSettings");
    QTRY_VERIFY(!settings->property("visible").toBool());
    QCOMPARE(desktop_->preferences().value("density").toString(), QString("standard"));
    if (auto *drawer = window_->findChild<QObject *>("fileDrawer"))
      QMetaObject::invokeMethod(drawer, "close");
  }

  void settingsDirtyLeaveCallbacks() {
    auto *workspace = item("workspace");
    auto *settings = window_->findChild<QObject *>("mcpSettingsDialog");
    QVERIFY(workspace && settings);
    const auto preferences = desktop_->preferences();
    const auto restore = qScopeGuard([&] {
      workspace->setProperty("settingsVisible", false);
      workspace->setProperty("tasksVisible", false);
      workspace->setProperty("conversionVisible", false);
      desktop_->preference("density", preferences.value("density"));
    });
    desktop_->preference("density", "standard");
    for (const auto &destination : {QString("tasks"), QString("conversion")}) {
      QVERIFY(QMetaObject::invokeMethod(settings, "open", Q_ARG(QVariant, "general")));
      QTRY_VERIFY(item("settingsDensityCompact"));
      QVERIFY(QMetaObject::invokeMethod(item("settingsDensityCompact"), "clicked"));
      QVERIFY(settings->property("dirty").toBool());
      QTRY_VERIFY(item("settingsDraftStatus"));
      QCOMPARE(item("settingsDraftStatus")->property("text").toString(), QString("有未保存的更改"));
      // Visibility/text are updated before the layout polish places the label.
      QTRY_VERIFY(item("settingsDraftStatus")->mapToScene({0,0}).y() >= window_->height() - 44);
      QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, destination)));
      QTRY_VERIFY(item("keepEditingSettings"));
      QCOMPARE(workspace->property("currentPage").toString(), QString("settings"));
      QVERIFY(QMetaObject::invokeMethod(item("keepEditingSettings"), "clicked"));
      QVERIFY(settings->property("dirty").toBool());
      QCOMPARE(desktop_->preferences().value("density").toString(), QString("standard"));
      QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, destination)));
      QTRY_VERIFY(item("discardAndLeaveSettings"));
      QVERIFY(QMetaObject::invokeMethod(item("discardAndLeaveSettings"), "clicked"));
      QTRY_COMPARE(workspace->property("currentPage").toString(), destination);
      QVERIFY(!settings->property("dirty").toBool());
      QVERIFY(!workspace->property("settingsDirty").toBool());
      QCOMPARE(desktop_->preferences().value("density").toString(), QString("standard"));
    }
  }


#ifdef FORMAVIEW_MODEL_EXPORT
  void sceneMalformedPreviewStorage() {
    try {
    const auto fixtures = requireFixture("FORMAVIEW_SCENE_REVIEW_FIXTURES");
    if (fixtures.isEmpty()) QSKIP("Set FORMAVIEW_SCENE_REVIEW_FIXTURES to review fixtures");
    for (const auto *name : {"sparse-outside-buffer.gltf", "offset-overflow.gltf", "deep-hierarchy.gltf"}) {
      const auto path = fixtures + "/" + name;
      QVERIFY(QFile::exists(path));
      QVERIFY_THROWS_EXCEPTION(formaview::skeletal::Failure, readModelDocument(path, {}));
    }
    // Positive controls: the guard must not disable valid sparse data or GLB.
    for (const auto *name : {"source.gltf", "valid-sparse.gltf", "source.glb"}) {
      QVERIFY(QFile::exists(fixtures + "/" + name));
      const auto model = readModelDocument(fixtures + "/" + name, {});
      QVERIFY2(model, name);
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void sceneExportGuiLifecycle() {
    try {
    const auto fixtures = requireFixture("FORMAVIEW_SCENE_EXPORT_FIXTURES");
    if (fixtures.isEmpty()) QSKIP("Set FORMAVIEW_SCENE_EXPORT_FIXTURES to scene_export_tests synthetic fixtures");
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace"); QVERIFY(service && workspace);
    desktop_->navigate(fixtures); QTRY_VERIFY(desktop_->directory() == fixtures && idle());
    desktop_->filter("", 0, 0); QTRY_VERIFY(idle());
    const auto index = static_cast<FileList *>(desktop_->files())->indexOf(fixtures + "/source.glb");
    QVERIFY(index >= 0); desktop_->select(index); QTRY_VERIFY(idle());
    QVERIFY(QMetaObject::invokeMethod(workspace, "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "")));
    QTRY_VERIFY(item("modelExportContent"));
    auto *pairing = window_->findChild<QQuickItem *>("modelExportPairing");
    QVERIFY(pairing);
    QCOMPARE(pairing->property("currentIndex").toInt(), 1);
    const auto cleanup = qScopeGuard([&] { if (auto *conversion = window_->findChild<QObject *>("conversionWorkspace")) QMetaObject::invokeMethod(conversion, "close"); });
    const auto edit = [&](const char *name, const QString &text) {
      auto *field = item(name); QVERIFY(field); field->forceActiveFocus();
      QVERIFY(QMetaObject::invokeMethod(field, "selectAll"));
      QInputMethodEvent event; event.setCommitString(text); QCoreApplication::sendEvent(field, &event);
      QCOMPARE(field->property("text").toString(), text);
    };
    const auto choose = [&](const char *name, int value) {
      auto *choice = item(name); QVERIFY(choice); choice->forceActiveFocus(); QTest::keyClick(window_, Qt::Key_Home);
      for (int n = 0; n < value; ++n) QTest::keyClick(window_, Qt::Key_Down);
      QCOMPARE(choice->property("currentIndex").toInt(), value);
    };
    const auto click = [&](const char *name) {
      auto *control = item(name); QVERIFY(control && control->isEnabled()); control->forceActiveFocus(); QTest::qWait(80);
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, control->mapToScene({control->width()/2,control->height()/2}).toPoint());
    };
    const auto output = root_ + "/scene-export"; QVERIFY(QDir().mkpath(output)); edit("conversionOutputRoot", output);
    choose("modelExportContent", 0);
    auto *pairedControl = window_->findChild<QQuickItem *>("modelExportPaired");
    QVERIFY(pairedControl); QVERIFY(!pairedControl->isVisible());
    click("modelExportInspect"); QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && !service->modelSources().isEmpty(), 10000);
    QCOMPARE(service->modelSources().front().toMap().value("clips").toList().size(), 2);
    QJsonArray jobs;
    for (int mode = 0; mode < 2; ++mode) {
      if (mode) click("editConversionSettings");
      choose("modelExportOrganization", mode == 0 ? 1 : 0);
      QCOMPARE(item("conversionNamingTemplate")->property("text").toString(), mode == 0 ? QString("{name}-animations.{ext}") : QString("{name}-{clip}.{ext}"));
      const auto previousJob = service->job().value("id").toString();
      save("scene-settings-" + QString::number(mode)); click("createImagePlan");
      // Model export starts a direct job. These fixtures have declared losses:
      // follow the UI's retry/review path before acknowledging and submitting.
      QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
          !service->job().value("id").toString().isEmpty() &&
          service->job().value("id").toString() != previousJob &&
          service->job().value("state") == "failed", 20000);
      for (const auto &v : service->job().value("items").toList()) {
        const auto entry = v.toMap();
        QCOMPARE(entry.value("error").toMap().value("code").toString(), QString("invalid_argument"));
        QVERIFY(entry.value("error").toMap().value("message").toString().contains("loss acknowledgement"));
        QVERIFY(!QFile::exists(entry.value("request").toMap().value("output").toString()));
      }
      click("retryImageJob");
      QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 20000);
      QCOMPARE(service->plan().value("items").toList().size(), mode == 0 ? 1 : 2);
      save("scene-preflight-" + QString::number(mode));
      if (auto *ack = item("acknowledgeImageLosses"); ack && !ack->property("checked").toBool()) click("acknowledgeImageLosses");
      click("submitImagePlan"); QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 20000);
      for (const auto &v : service->job().value("items").toList()) {
        const auto result = v.toMap().value("result").toMap();
        const auto doc = formaview::skeletal::FbxDocument::read(std::filesystem::path(result.value("committed_output").toString().toStdWString()));
        QCOMPARE(doc.data().clips.size(), mode == 0 ? 2u : 1u); QCOMPARE(doc.data().meshes.size(), 1u);
        for (const auto &clip : doc.data().clips) {
          QCOMPARE(clip.start, clip.source.original_name == "Move" ? 2.0 : 7.0);
          QCOMPARE(clip.end, clip.source.original_name == "Move" ? 4.0 : 9.0);
        }
      }
      jobs.append(QJsonObject::fromVariantMap(service->job()));
      item("conversionSteps")->setProperty("currentIndex", 1);
    }
    QStringList sources;
    for (const auto *suffix : {"obj", "gltf", "glb", "pmx", "vrm"}) sources.append(fixtures + "/source." + suffix);
    QVariantMap scope{{"input_roots", QStringList{fixtures}}, {"output_roots", QStringList{output}}, {"allow_overwrite", false}};
    service->preflight(sources, scope, {{"target", "fbx"}, {"export_content", "model"}}, "batch-{index}.{ext}", "skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 20000);
    QCOMPARE(service->plan().value("items").toList().size(), 5);
    // R08: the same preflight losses read in all three languages while the
    // technical code stays available as a copyable second line.
    item("conversionSteps")->setProperty("currentIndex", 1);
    for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language);
      QTest::qWait(150);
      const auto losses = visualItems(window_->contentItem(), "conversionItemLoss");
      QVERIFY2(!losses.isEmpty(), "preflight shows loss rows");
      for (auto *loss : losses) {
        auto text = loss->property("explanation").toString();
        text.remove(loss->property("detail").toString().section(": ", 0, 0)); // source names (e.g. morph names) are data, not wording
        QVERIFY2(!text.isEmpty(), qPrintable(loss->property("code").toString()));
        const bool cjk = std::any_of(text.begin(), text.end(), [](QChar c) { return c.unicode() >= 0x3400 && c.unicode() <= 0x9fff; });
        QVERIFY2(cjk == (language != "en"), qPrintable(language + ": " + text));
        QVERIFY2(loss->property("technical").toString().startsWith(loss->property("code").toString()), "technical code kept");
      }
      save("scene-batch-losses-" + language);
    }
    desktop_->setLanguage("zh-CN");
    service->submit(true); QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 20000);
    for (const auto &v : service->job().value("items").toList()) {
      const auto doc = formaview::skeletal::FbxDocument::read(std::filesystem::path(v.toMap().value("result").toMap().value("committed_output").toString().toStdWString()));
      QCOMPARE(doc.data().meshes.size(), 1u); QVERIFY(doc.data().clips.empty());
    }
    jobs.append(QJsonObject::fromVariantMap(service->job())); evidence_["scene_export_gui"] = jobs;
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void preflightCombinedFilters() {
    QVariantList entries;
    for (int i = 0; i < 474; ++i) {
      const auto state = i < 200 ? "ready" : i < 300 ? "failed" : i < 400 ? "pending" : "cancelled";
      const auto format = i < 200 ? "png" : i < 300 ? "jpeg" : i < 400 ? "fbx" : "exr";
      entries.append(QVariantMap{{"index", i}, {"status", state},
          {"request", QVariantMap{{"input", QString("C:/source/alpha-%1.psa").arg(i, 3, 10, QChar('0'))},
              {"output", QString("C:/output/result-%1.%2").arg(i).arg(format)},
              {"options", QVariantMap{{"target", format}}}}},
          {"preflight", QVariantMap{{"losses", i < 50 ? QVariantList{QVariantMap{{"code", "alpha_dropped"}, {"detail", "Alpha channel omitted"}}} : QVariantList{}}}}});
    }
    QVariantMap snapshot{{"id", "filter-fixture"}, {"state", "ready"}, {"total", 474},
                         {"approval_digest", "fixture-digest"}, {"items", entries}};
    QSignalSpy warnings(engine_.get(), &QQmlEngine::warnings);
    QQmlComponent component(engine_.get());
    component.loadFromModule("FormaView.TestUI", "ConversionResults");
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    std::unique_ptr<QObject> object(component.createWithInitialProperties(
        {{"controller", QVariant::fromValue(desktop_.get())}, {"snapshot", snapshot}}));
    auto *panel = qobject_cast<QQuickItem *>(object.get()); QVERIFY(panel);
    QQuickWindow probe;
    probe.setColor(QColor("#1c1c1e")); probe.resize(1060, 760);
    panel->setParentItem(probe.contentItem()); panel->setPosition({20, 20}); panel->setSize({1020, 720});
    probe.show(); QVERIFY(QTest::qWaitForWindowExposed(&probe));
    const auto find = [&](const char *name) { return panel->findChild<QQuickItem *>(name); };
    auto *filters = find("preflightFilters"), *list = find("preflightResultsList");
    auto *search = find("preflightSearch"), *kind = find("preflightKind"), *format = find("preflightFormat");
    QVERIFY(filters && list && search && kind && format);
    const auto reset = [&] { return QMetaObject::invokeMethod(find("clearPreflightFilters"), "clicked"); };
    const auto state = [&](const char *name) {
      const auto matches = visualItems(panel, "preflightState-" + QString::fromUtf8(name));
      if (matches.isEmpty()) return false;
      auto *check = matches.front(); check->setProperty("checked", !check->property("checked").toBool());
      return QMetaObject::invokeMethod(check, "toggled");
    };
    QTRY_COMPARE(list->property("count").toInt(), 474);
    QVERIFY(state("ready")); QTRY_COMPARE(list->property("count").toInt(), 200);
    QVERIFY(state("failed")); QTRY_COMPARE(list->property("count").toInt(), 300);
    find("preflightWarnings")->setProperty("checked", true);
    QTRY_COMPARE(list->property("count").toInt(), 50);
    search->setProperty("text", "ALPHA-004"); QTRY_COMPARE(list->property("count").toInt(), 1);
    QVERIFY(find("acknowledgeImageLosses")->isVisible()); QVERIFY(!find("submitImagePlan")->isEnabled());
    QTest::qWait(80); QVERIFY(captureWindow(&probe).save(root_ + "/filters-combined.png"));
    QVERIFY(reset()); QTRY_COMPARE(list->property("count").toInt(), 474);
    kind->setProperty("currentIndex", 2); QTRY_COMPARE(list->property("count").toInt(), 100);
    // Open the real popup and select the last entry through keyboard input.
    probe.requestActivate();
    QTRY_COMPARE(QGuiApplication::focusWindow(), &probe);
    QTest::mouseClick(&probe, Qt::LeftButton, Qt::NoModifier,
                      format->mapToScene(QPointF(format->width()/2, format->height()/2)).toPoint());
    auto *popup = format->property("popup").value<QObject *>(); QVERIFY(popup);
    QTRY_VERIFY(popup->property("visible").toBool());
    QTest::keyClick(&probe, Qt::Key_End);
    QTest::keyClick(&probe, Qt::Key_Return);
    QTRY_COMPARE(format->property("currentIndex").toInt(), 4);
    QTRY_COMPARE(list->property("count").toInt(), 0);
    QVERIFY(reset()); QTRY_COMPARE(list->property("count").toInt(), 474);
    QCOMPARE(format->property("currentIndex").toInt(), 0);
    search->setProperty("text", "RESULT-473.EXR"); QTRY_COMPARE(list->property("count").toInt(), 1);
    QVERIFY(!find("submitImagePlan")->isEnabled()); // Hidden losses still require whole-plan acknowledgement.
    QVERIFY(reset());
    QTRY_COMPARE(list->property("count").toInt(), 474);
    QVERIFY(QMetaObject::invokeMethod(list, "positionViewAtEnd"));
    QTRY_VERIFY(list->property("contentY").toDouble() > 1000);
    auto details = visualItems(panel, "conversionItemDetails"); QVERIFY(!details.isEmpty());
    QVERIFY(QMetaObject::invokeMethod(details.back(), "clicked"));
    search->setProperty("text", "alpha-000"); QTRY_COMPARE(list->property("count").toInt(), 1);
    QTRY_VERIFY(list->property("contentY").toDouble() < 1);
    QTest::qWait(80);
    details = visualItems(panel, "conversionItemDetails"); QVERIFY(!details.isEmpty());
    QCOMPARE(details.front()->property("text").toString(), QString::fromUtf8("详情"));
    QVERIFY(reset()); QVERIFY(state("pending")); QTRY_COMPARE(list->property("count").toInt(), 100);
    for (int i = 300; i < 400; ++i) { auto row = entries[i].toMap(); row["status"] = "ready"; entries[i] = row; }
    snapshot["items"] = entries; QVERIFY(panel->setProperty("snapshot", snapshot));
    QTRY_COMPARE(list->property("count").toInt(), 0);
    QVERIFY(state("pending")); QTRY_COMPARE(list->property("count").toInt(), 474);
    search->setProperty("text", "missing"); QTRY_COMPARE(list->property("count").toInt(), 0);
    probe.resize(720, 760); panel->setWidth(680); QTest::qWait(80);
    QVERIFY(captureWindow(&probe).save(root_ + "/filters-narrow-empty.png"));
    snapshot["id"] = "next-plan"; QVERIFY(panel->setProperty("snapshot", snapshot));
    QTRY_COMPARE(list->property("count").toInt(), 474); QVERIFY(!filters->property("active").toBool());
    QCOMPARE(panel->property("snapshot").toMap().value("items").toList(), entries);
    QTest::qWait(80); QVERIFY(captureWindow(&probe).save(root_ + "/filters-all.png"));
    QCOMPARE(warnings.size(), 0);
    evidence_["preflight_filters"] = "474 items; status OR, warning/kind/format/path AND; reset, empty, live states, details reuse, count, whole-plan losses and narrow layout";
    panel->setParentItem(nullptr);
  }
  void modelScopeValidation() {
    try {
    const auto fixtures = requireFixture("FORMAVIEW_MODEL_EXPORT_FIXTURES");
    if (fixtures.isEmpty()) QSKIP("Set FORMAVIEW_MODEL_EXPORT_FIXTURES to synthetic ActorX fixtures");
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace");
    QVERIFY(service && workspace);
    const auto input = root_ + "/scope-input", output = root_ + "/scope-output";
    QVERIFY(QDir().mkpath(input)); QVERIFY(QDir().mkpath(output));
    QVERIFY(QFile::copy(fixtures + "/source.psk", input + "/reference.psk"));
    QStringList sources;
    for (int i = 0; i < 65; ++i) {
      const auto source = input + QString("/animation-%1.psa").arg(i);
      QVERIFY(QFile::copy(fixtures + "/source.psa", source)); sources.append(source);
    }
    QMap<QString, QByteArray> originalSources;
    for (const auto &path : sources + QStringList{input + "/reference.psk"}) {
      QFile file(path); QVERIFY(file.open(QIODevice::ReadOnly)); originalSources[path] = file.readAll();
    }
    QVERIFY(QMetaObject::invokeMethod(workspace, "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "")));
    auto *conversion = window_->findChild<QObject *>("conversionWorkspace");
    QVERIFY(conversion);
    const auto cleanup = qScopeGuard([&] { QMetaObject::invokeMethod(conversion, "close"); });
    QVERIFY(conversion->setProperty("modelInputs", sources));
    QVERIFY(conversion->setProperty("modelMode", false));
    QTRY_VERIFY(item("conversionOutputRoot"));
    QTRY_VERIFY(item("conversionPngCompression"));
    QCOMPARE(item("conversionPngCompression")->property("value").toInt(), 0);
    QVERIFY(conversion->setProperty("modelMode", true));
    QTRY_VERIFY(!item("conversionPngCompression"));
    QVERIFY(!item("conversionInputRoot"));
    item("conversionOutputRoot")->setProperty("text", "");
    item("modelExportPaired")->setProperty("text", input + "/reference.psk");
    item("conversionTaskName")->setProperty("text", "角色动作批次");
    item("conversionTaskCategory")->setProperty("text", "回归验证");
    auto *preflight = item("createImagePlan"); QVERIFY(preflight);
    QTRY_VERIFY(!preflight->isEnabled());
    const QVariantMap options{{"target", "fbx"}, {"export_content", "animation"},
        {"paired_file", input + "/reference.psk"}, {"file_organization", "per-clip"}};
    item("conversionOutputRoot")->setProperty("text", output);
    QTRY_VERIFY(preflight->isEnabled());
    const auto previousJob = service->job().value("id").toString();
    QVERIFY(QMetaObject::invokeMethod(preflight, "clicked"));
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
        service->job().value("id").toString() != previousJob &&
        service->job().value("state") == "failed", 60000);
    QCOMPARE(service->job().value("items").toList().size(), 130);
    for (const auto &value : service->job().value("items").toList()) {
      const auto entry = value.toMap();
      QCOMPARE(entry.value("error").toMap().value("code").toString(), QString("invalid_argument"));
      QVERIFY(entry.value("error").toMap().value("message").toString().contains("loss acknowledgement"));
      QVERIFY(!QFile::exists(entry.value("request").toMap().value("output").toString()));
    }
    QTRY_VERIFY(item("retryImageJob"));
    QVERIFY(QMetaObject::invokeMethod(item("retryImageJob"), "clicked"));
    QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready",
                             qPrintable(service->error()), 30000);
    QCOMPARE(service->plan().value("items").toList().size(), 130);
    evidence_["model_scope_ready"] = QJsonObject::fromVariantMap(service->plan());
    service->submit(true);
    QTRY_VERIFY(!service->busy() && !service->job().value("id").toString().isEmpty());
    item("conversionSteps")->setProperty("currentIndex", 2);
    QTRY_VERIFY(item("pauseImageJob"));
    QVERIFY(QMetaObject::invokeMethod(item("pauseImageJob"), "clicked"));
    QTRY_COMPARE_WITH_TIMEOUT(service->job().value("state").toString(), QString("paused"), 15000);
    const auto pausedItems = service->job().value("items");
    QTest::qWait(200); QCOMPARE(service->job().value("items"), pausedItems);
    save("task-paused");
    QVERIFY(QMetaObject::invokeMethod(item("pauseImageJob"), "clicked"));
    QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded",
                             qPrintable(service->error()), 60000);
    const auto outputs = service->job().value("items").toList(); QCOMPARE(outputs.size(), 130);
    QCOMPARE(service->job().value("name").toString(), QString("角色动作批次"));
    QCOMPARE(service->job().value("category").toString(), QString("回归验证"));
    item("conversionSteps")->setProperty("currentIndex", 2);
    QTRY_VERIFY(item("imageJobChoice"));
    QTRY_VERIFY(item("imageJobChoice")->property("displayText").toString().contains("角色动作批次"));
    QTRY_VERIFY(item("conversionBatchList"));
    QTRY_VERIFY(item("selectedBatchHeading")->property("text").toString().contains("角色动作批次"));
    const auto batchCardName = QString("conversionBatch_") + service->job().value("id").toString();
    QTRY_VERIFY(item(qPrintable(batchCardName)));
    QTRY_VERIFY(item(qPrintable(batchCardName))->property("checked").toBool());
    QVERIFY(item("jobCategoryFilter"));
    auto *categoryFilter = item("jobCategoryFilter");
    int categoryIndex = -1;
    for (int i = 1; i < categoryFilter->property("count").toInt(); ++i) {
      QString label;
      QVERIFY(QMetaObject::invokeMethod(categoryFilter, "textAt", Q_RETURN_ARG(QString, label), Q_ARG(int, i)));
      if (label == QString::fromUtf8("回归验证")) categoryIndex = i;
    }
    QVERIFY(categoryIndex > 0);
    categoryFilter->setProperty("currentIndex", categoryIndex);
    QVERIFY(QMetaObject::invokeMethod(categoryFilter, "activated", Q_ARG(int, categoryIndex)));
    QTRY_VERIFY(item("imageJobChoice")->property("displayText").toString().contains("回归验证"));
    save("named-model-batch");
    QTRY_VERIFY(QFileInfo::exists(qEnvironmentVariable("FORMAVIEW_IMAGE_STATE_ROOT") + "/desktop-history.json"));
    {
      ImageJobs reopened;
      QVERIFY(!reopened.jobs().isEmpty());
      const auto restored = reopened.jobSnapshot(service->job().value("id").toString());
      QCOMPARE(restored.value("id"), service->job().value("id"));
      QCOMPARE(restored.value("name").toString(), QString("角色动作批次"));
      QCOMPARE(restored.value("items").toList().size(), 130);
    }
    for (const auto &v : outputs) {
      const auto result = v.toMap().value("result").toMap();
      const auto path = result.value("committed_output").toString();
      QVERIFY(!path.isEmpty());
      const auto fbx = formaview::skeletal::FbxDocument::read(std::filesystem::path(path.toStdWString()));
      QVERIFY(fbx.data().meshes.empty()); QCOMPARE(fbx.data().clips.size(), 1u);
      const auto expectedClip = result.value("clips").toList().front().toMap();
      QVERIFY(std::abs(fbx.data().clips.front().start - expectedClip.value("start").toDouble()) < 1e-6);
      QVERIFY(std::abs(fbx.data().clips.front().end - expectedClip.value("end").toDouble()) < 1e-6);
    }
    evidence_["model_scope_export"] = QJsonObject::fromVariantMap(service->job());
    QJsonArray singleExports;
    const QVariantMap scope{{"input_roots", QStringList{input}}, {"output_roots", QStringList{output}}};
    for (const bool paired : {false, true}) {
      auto singleOptions = options;
      if (!paired) singleOptions.remove("paired_file");
      service->preflight({sources.front()}, scope, singleOptions,
                         paired ? "single-paired-{clip}.{ext}" : "single-auto-{clip}.{ext}", "skip");
      QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready",
                               qPrintable(service->error()), 30000);
      QCOMPARE(service->plan().value("items").toList().size(), 2);
      service->submit(true);
      QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 30000);
      for (const auto &value : service->job().value("items").toList()) {
        const auto result = value.toMap().value("result").toMap();
        const auto doc = formaview::skeletal::FbxDocument::read(std::filesystem::path(result.value("committed_output").toString().toStdWString()));
        QVERIFY(doc.data().meshes.empty()); QCOMPARE(doc.data().clips.size(), 1u);
        const auto expected = result.value("clips").toList().front().toMap();
        QVERIFY(std::abs(doc.data().clips.front().end - expected.value("end").toDouble()) < 1e-6);
      }
      singleExports.append(QJsonObject::fromVariantMap(service->job()));
    }
    evidence_["model_scope_single_exports"] = singleExports;
    const auto outside = root_ + "/outside-reference.psk";
    QVERIFY(QFile::copy(fixtures + "/source.psk", outside));
    auto denied = options; denied["paired_file"] = outside;
    service->preflight({sources.front()}, scope, denied, "outside-{clip}.{ext}", "skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") != "planning", 30000);
    const auto failed = QJsonDocument(QJsonObject::fromVariantMap(service->plan())).toJson();
    QVERIFY2(service->plan().value("state") == "failed", failed.constData());
    QVERIFY2(failed.contains("out_of_scope"), failed.constData());
    QVERIFY(QDir(output).entryList({"outside-*"}, QDir::Files).isEmpty());
    evidence_["model_scope_outside_rejected"] = QJsonObject::fromVariantMap(service->plan());
    for (auto it = originalSources.cbegin(); it != originalSources.cend(); ++it) {
      QFile file(it.key()); QVERIFY(file.open(QIODevice::ReadOnly)); QCOMPARE(file.readAll(), it.value());
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelExportGuiLifecycle() {
    try {
    const auto fixtures = requireFixture("FORMAVIEW_MODEL_EXPORT_FIXTURES");
    if (fixtures.isEmpty()) QSKIP("Set FORMAVIEW_MODEL_EXPORT_FIXTURES to skeletal_tests fbx synthetic fixtures");
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace");
    QVERIFY(service && workspace);
    const auto source = fixtures + "/source.psk";
    desktop_->navigate(fixtures);
    QTRY_VERIFY(desktop_->directory() == fixtures && idle());
    desktop_->filter("", 0, 0);
    QTRY_VERIFY(idle());
    const auto index = static_cast<FileList *>(desktop_->files())->indexOf(source);
    QVERIFY(index >= 0);
    desktop_->select(index);
    QTRY_VERIFY(idle());
    QVERIFY(QMetaObject::invokeMethod(workspace, "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "")));
    QTRY_VERIFY(item("modelExportContent"));
    const auto cleanup = qScopeGuard([&] {
      if (auto *conversion = window_->findChild<QObject *>("conversionWorkspace"))
        QMetaObject::invokeMethod(conversion, "close");
    });
    const auto edit = [&](const char *name, const QString &text) {
      auto *field = item(name); QVERIFY(field);
      field->forceActiveFocus();
      QVERIFY(QMetaObject::invokeMethod(field, "selectAll"));
      QInputMethodEvent event; event.setCommitString(text);
      QCoreApplication::sendEvent(field, &event);
      QCOMPARE(field->property("text").toString(), text);
    };
    const auto choose = [&](const char *name, int value) {
      auto *choice = item(name); QVERIFY(choice);
      window_->requestActivate();
      QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
      choice->forceActiveFocus();
      QTRY_VERIFY(choice->hasActiveFocus());
      QTest::keyClick(window_, Qt::Key_Home);
      for (int n = 0; n < value; ++n) QTest::keyClick(window_, Qt::Key_Down);
      QCOMPARE(choice->property("currentIndex").toInt(), value);
    };
    const auto click = [&](const char *name) {
      auto *control = item(name); QVERIFY(control && control->isEnabled());
      window_->requestActivate();
      QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
      QSignalSpy activated(control, SIGNAL(clicked()));
      QVERIFY(activated.isValid());
      control->forceActiveFocus(Qt::TabFocusReason);
      QTRY_VERIFY(control->hasActiveFocus());
      const auto visibleCenter = [&] {
        const auto point = control->mapToScene({control->width()/2, control->height()/2});
        if (!QRectF(0, 0, window_->width(), window_->height()).contains(point)) return false;
        for (auto *ancestor = control->parentItem(); ancestor; ancestor = ancestor->parentItem())
          if (ancestor->clip() && !ancestor->contains(ancestor->mapFromScene(point))) return false;
        return true;
      };
      const auto diagnose = qScopeGuard([&] {
        if (activated.isEmpty()) {
          qWarning() << "Model button input missed" << name << control->mapToScene({0,0})
                     << "visible center" << visibleCenter() << "focus" << control->hasActiveFocus();
          save("model-button-missed-" + QString::fromLatin1(name));
        }
      });
      QTRY_VERIFY_WITH_TIMEOUT(visibleCenter(), 5000);
      // Exercise real keyboard activation after focus-driven scrolling settles.
      // Other conversion flows retain their mouse click coverage.
      QTest::keyClick(window_, Qt::Key_Space);
      QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, 2000);
    };
    const auto output = root_ + "/model-export";
    QVERIFY(QDir().mkpath(output));
    edit("conversionOutputRoot", output);
    click("conversionNamingHelp");
    QQuickWindow *help = nullptr;
    QTRY_VERIFY([&] { for (auto *w : QGuiApplication::allWindows()) if (w->objectName() == "conversionNamingWindow") help = qobject_cast<QQuickWindow *>(w); return help != nullptr; }());
    QCOMPARE(help->modality(), Qt::NonModal);
    choose("modelExportContent", 0);
    edit("modelExportPaired", fixtures + "/source.psa");
    QVERIFY(help->isVisible());
    QVERIFY(captureWindow(help).save(root_ + "/model-naming-help.png"));
    help->close();
    click("modelExportInspect");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && !service->modelSources().isEmpty(), 10000);
    QCOMPARE(service->modelSources().front().toMap().value("clips").toList().size(), 2);
    QJsonArray jobs;
    for (int mode = 0; mode < 4; ++mode) {
      if (mode) { auto *steps = item("conversionSteps"); QVERIFY(steps); steps->setProperty("currentIndex", 0); }
      choose("modelExportContent", mode == 0 ? 0 : mode == 2 ? 1 : 2);
      if (mode != 2) {
        choose("modelExportPairing", mode % 2);
        choose("modelExportBakeBudget", 2);
        choose("modelExportBakePolicy", mode == 1 ? 1 : 0);
      }
      if (mode == 1) {
        choose("modelExportOrganization", 1);
        choose("modelExportAxes", 3);
        choose("modelExportUnit", 2);
        QCOMPARE(item("conversionNamingTemplate")->property("text").toString(), QString("{name}-animations.{ext}"));
      }
      if (mode == 2) edit("conversionNamingTemplate", "{name}-model.{ext}");
      if (mode == 3) {
        choose("modelExportOrganization", 0);
        choose("modelExportClipMode", 1);
        // Under load the synthesized click can occasionally fail to toggle
        // the checkbox (Qt delivery timing). Verify the selection at the QML
        // property level and retry the click when it did not register; the
        // assertion below still requires a registered selection.
        auto *settings = window_->findChild<QQuickItem *>("modelExportSettings");
        QVERIFY(settings);
        // Keyboard activation (focus + Space) instead of a synthesized mouse
        // click: coordinate delivery can miss the delegate under load, while
        // keyboard selection is an equivalent real user path.
        for (int attempt = 0; attempt < 3 &&
                            settings->property("selectedClips").toStringList().isEmpty();
             ++attempt) {
          QTRY_VERIFY_WITH_TIMEOUT(item("modelExportClip") && item("modelExportClip")->isEnabled(), 5000);
          auto *clip = item("modelExportClip");
          clip->forceActiveFocus();
          QTest::qWait(60);
          QTest::keyClick(window_, Qt::Key_Space);
          QTRY_VERIFY_WITH_TIMEOUT(
              !settings->property("selectedClips").toStringList().isEmpty(), 2000);
        }
        QVERIFY2(!settings->property("selectedClips").toStringList().isEmpty(),
                 "selected-clip toggle did not register");
        edit("conversionNamingTemplate", "{name}-selected-{clip}.{ext}");
      }
      if (mode == 1) {
        const auto originalSize = window_->size();
        window_->resize(window_->minimumWidth(), window_->minimumHeight());
        for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
          desktop_->setLanguage(language);
          QTest::qWait(80);
          QCOMPARE(item("modelExportContent")->property("currentIndex").toInt(), 2);
          QCOMPARE(item("modelExportOrganization")->property("currentIndex").toInt(), 1);
          QCOMPARE(item("modelExportAxes")->property("currentIndex").toInt(), 3);
          QCOMPARE(item("modelExportUnit")->property("currentIndex").toInt(), 2);
          QCOMPARE(item("conversionCategory")->property("currentIndex").toInt(), 1);
          save("model-narrow-" + language);
        }
        desktop_->setLanguage("zh-CN");
        window_->resize(originalSize);
        QTest::qWait(80);
      }
      save("model-settings-" + QString::number(mode));
      const auto previousJob = service->job().value("id");
      click("createImagePlan");
      if (mode == 1) {
        QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready",
                                  qPrintable(service->error()), 20000);
        QCOMPARE(item("conversionSteps")->property("currentIndex").toInt(), 1);
        QVERIFY(item("submitImagePlan") && !item("submitImagePlan")->isEnabled());
        click("acknowledgeImageLosses");
        click("submitImagePlan");
      }
      QTRY_VERIFY_WITH_TIMEOUT(service->job().value("id") != previousJob, 20000);
      QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && !service->job().value("id").toString().isEmpty() &&
          !(QStringList{"queued", "running", "planning"}).contains(service->job().value("state").toString()), qPrintable(service->error()), 30000);
      QCOMPARE(item("conversionSteps")->property("currentIndex").toInt(), 2);
      const auto items = service->job().value("items").toList();
      save("model-direct-" + QString::number(mode));
      QCOMPARE(items.size(), mode == 0 ? 2 : 1);
      for (const auto &v : items) {
        const auto entry = v.toMap();
        const auto request = entry.value("request").toMap();
        const auto options = request.value("options").toMap();
        if (mode != 2) {
          QCOMPARE(options.value("bake_memory_mib").toInt(), 1024);
          QCOMPARE(options.value("bake_policy").toString(), mode == 1 ? QString("bounded") : QString("strict"));
        } else {
          QVERIFY(!options.contains("bake_memory_mib") && !options.contains("bake_policy"));
          QVERIFY(options.value("static_mesh").toBool());
        }
        if (mode != 2) QCOMPARE(request.value("options").toMap().value("pairing_policy").toString(),
                               mode % 2 ? QString("reference-skeleton") : QString("strict-records"));
        if (entry.value("status") == "failed") QVERIFY(!QFile::exists(request.value("output").toString()));
        const auto preflight = entry.value("preflight").toMap();
        QCOMPARE(preflight.value("clips").toList().size(), mode == 2 ? 0 : mode == 1 ? 2 : 1);
        QCOMPARE(preflight.value("root_motion").toString(), QString("source"));
      }
      if (service->job().value("state") != "succeeded") {
        click("retryImageJob");
        QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 20000);
        if (auto *ack = item("acknowledgeImageLosses")) {
          if (!ack->property("checked").toBool()) click("acknowledgeImageLosses");
        }
        click("submitImagePlan");
      }
      QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", qPrintable(service->error()), 20000);
      for (const auto &v : service->job().value("items").toList()) {
        const auto entry = v.toMap();
        const auto result = entry.value("result").toMap();
        const auto file = result.value("committed_output", result.value("output")).toString();
        const auto doc = formaview::skeletal::FbxDocument::read(std::filesystem::path(file.toStdWString()));
        QCOMPARE(doc.data().clips.size(), mode == 2 ? 0u : mode == 1 ? 2u : 1u);
        QCOMPARE(doc.data().meshes.empty(), mode == 1 || mode == 3);
        if (mode == 1) {
          QCOMPARE(doc.data().metres_per_unit, 1.0);
          QVERIFY(doc.data().clips[0].source.original_name != doc.data().clips[1].source.original_name);
          for (size_t c = 0; c < doc.data().clips.size(); ++c) {
            const auto &clip = doc.data().clips[c];
            QCOMPARE(clip.start, 0.0);
            QVERIFY(clip.end > clip.start);
            QVERIFY(!doc.evaluate(c, (clip.start + clip.end)/2).world.empty());
          }
        }
      }
      jobs.append(QJsonObject::fromVariantMap(service->job()));
    }
    evidence_["model_export_gui"] = jobs;
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
#endif

  void exportFolderPicker() {
    try {
    const auto folder = root_ + "/输出 空格 #100%";
    QVERIFY(QDir().mkpath(folder));
    const auto expected = QUrl::fromLocalFile(folder);
    QCOMPARE(desktop_->existingFolderUrl(folder), expected);
    QCOMPARE(desktop_->existingFolderUrl(folder + "/未创建/子目录"), expected);
    QCOMPARE(desktop_->existingFolderUrl(QDir::toNativeSeparators(folder)), expected);
    QCOMPARE(desktop_->existingFolderUrl(expected.toString()), expected);
    for (const auto &drive : QDir::drives())
      QCOMPARE(desktop_->existingFolderUrl(drive.absoluteFilePath()),
               QUrl::fromLocalFile(drive.isDir() ? drive.absoluteFilePath() : QDir::homePath()));
    auto *workspace = item("workspace"); QVERIFY(workspace);
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_COMPARE(desktop_->asset().value("path").toString(), small_ + "/唯一图片.png");
    for (const auto mode : {0, 1, 2}) {
      if (qEnvironmentVariableIsSet("FORMAVIEW_FOLDER_NATIVE_CAPTURE") &&
          mode != qEnvironmentVariableIntValue("FORMAVIEW_FOLDER_NATIVE_MODE")) continue;
      QObject *container = window_;
      QQuickWindow *quick = nullptr;
      if (mode) {
        if (mode == 2) {
          const auto animation = requireFixture("FORMAVIEW_MODEL_EXPORT_FIXTURES") + "/source.psa";
          desktop_->openPath(animation);
          QTRY_COMPARE(desktop_->asset().value("path").toString(), animation);
        }
        QVERIFY(QMetaObject::invokeMethod(workspace, "openQuickExport", Q_ARG(QVariant, mode == 2 ? "animation" : "texture")));
        QTRY_VERIFY(([&] {
          for (auto *w : QGuiApplication::topLevelWindows())
            if (w->objectName() == "quickExportWindow" && w->isVisible()) {
              quick = qobject_cast<QQuickWindow *>(w); return true;
            }
          return false;
        })());
        container = quick;
      } else {
        QVERIFY(QMetaObject::invokeMethod(workspace, "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "")));
      }
      auto *field = container->findChild<QObject *>("conversionOutputRoot"); QVERIFY(field);
      auto *button = container->findChild<QObject *>("chooseConversionOutput"); QVERIFY(button);
      auto *dialog = container->findChild<QObject *>("conversionOutputDialog"); QVERIFY(dialog);
      const auto cleanup = qScopeGuard([&] {
        if (dialog->property("visible").toBool()) {
#ifdef Q_OS_WIN
          QTRY_VERIFY_WITH_TIMEOUT(nativeDialog() != nullptr, 10000);
          QVERIFY(PostMessageW(nativeDialog(), WM_COMMAND, IDCANCEL, 0));
#else
          QVERIFY(QMetaObject::invokeMethod(dialog, "reject"));
#endif
          QTRY_VERIFY(!dialog->property("visible").toBool());
        }
        if (quick) {
          quick->close();
          QTRY_VERIFY(!quick->isVisible());
        }
        else if (auto *conversion = window_->findChild<QObject *>("conversionWorkspace"))
          QMetaObject::invokeMethod(conversion, "close");
      });
      for (const auto &entered : {folder, folder + "/尚未创建/结果"}) {
        QVERIFY(field->setProperty("text", entered));
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QTRY_VERIFY(dialog->property("visible").toBool());
#ifdef Q_OS_WIN
        // QML visible precedes Qt's deferred native-dialog thread startup.
        // Cancel through the shell itself so its worker unwinds before QML
        // observes rejection; directly rejecting QML can clear its helper
        // while Qt's native thread still uses it.
        QTRY_VERIFY_WITH_TIMEOUT(nativeDialog() != nullptr, 10000);
        const auto nativeHandle = nativeDialog();
        QVERIFY(nativeHandle);
#endif
        QCOMPARE(dialog->property("currentFolder").toUrl(), expected);
        if (entered == folder && qEnvironmentVariableIsSet("FORMAVIEW_FOLDER_NATIVE_CAPTURE")) {
          const auto marker = root_ + "/native-" + QString::number(mode);
          QFile ready(marker + ".ready"); QVERIFY(ready.open(QIODevice::WriteOnly)); ready.write(folder.toUtf8()); ready.close();
          QElapsedTimer wait; wait.start();
          while (!QFileInfo::exists(marker + ".continue") && wait.elapsed() < 60000) QTest::qWait(100);
          QVERIFY2(QFileInfo::exists(marker + ".continue"), "Native dialog observation must complete before resuming");
#ifdef Q_OS_WIN
          QVERIFY(PostMessageW(nativeHandle, WM_COMMAND, IDCANCEL, 0));
#else
          QVERIFY(QMetaObject::invokeMethod(dialog, "reject"));
#endif
          QTRY_VERIFY(!dialog->property("visible").toBool());
          QCOMPARE(field->property("text").toString(), entered);
#ifdef Q_OS_WIN
          QTRY_VERIFY_WITH_TIMEOUT(!IsWindow(nativeHandle), 10000);
#endif
          break;
        }
#ifdef Q_OS_WIN
        QVERIFY(PostMessageW(nativeHandle, WM_COMMAND, IDCANCEL, 0));
#else
        QVERIFY(QMetaObject::invokeMethod(dialog, "reject"));
#endif
        QTRY_VERIFY(!dialog->property("visible").toBool());
#ifdef Q_OS_WIN
        QTRY_VERIFY_WITH_TIMEOUT(!IsWindow(nativeHandle), 10000);
#endif
        QCOMPARE(field->property("text").toString(), entered);
      }
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }

#ifdef FORMAVIEW_MODEL_EXPORT
  void modelDirectExportBatch() {
    try {
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs()); QVERIFY(service);
    const auto originalFixtures = requireFixture("FORMAVIEW_MODEL_EXPORT_FIXTURES"); QVERIFY(!originalFixtures.isEmpty());
    const auto fixtures = root_ + "/lossless-fixtures"; QVERIFY(QDir().mkpath(fixtures));
    // Existing synthetic fixtures intentionally contain an unsupported FUTURE
    // chunk to test loss confirmation. This benchmark uses lossless inputs.
    for (const auto &extension : {QString("psk"), QString("psa")}) {
      QFile input(originalFixtures + "/source." + extension); QVERIFY(input.open(QIODevice::ReadOnly));
      const auto data = input.readAll(); QByteArray clean;
      for (qsizetype offset = 0; offset < data.size();) {
        QVERIFY(data.size() - offset >= 32);
        qint32 size{}, count{};
        std::memcpy(&size, data.constData() + offset + 24, 4);
        std::memcpy(&count, data.constData() + offset + 28, 4);
        QVERIFY(size >= 0 && count >= 0);
        const auto length = 32 + qint64(size) * count; QVERIFY(length <= data.size() - offset);
        if (!data.mid(offset, 20).startsWith("FUTURE")) clean.append(data.mid(offset, length));
        offset += length;
      }
      QFile destination(fixtures + "/source." + extension); QVERIFY(destination.open(QIODevice::WriteOnly));
      QCOMPARE(destination.write(clean), clean.size());
    }
    const auto output = root_ + "/direct-55"; QVERIFY(QDir().mkpath(output));
    QStringList inputs;
    for (int i = 0; i < 27; ++i) inputs.append(fixtures + "/source.psa");
    inputs.insert(1, fixtures + "/missing-animation.psa");
    const QVariantMap scope{{"input_roots", QStringList{fixtures}}, {"output_roots", QStringList{output}}, {"allow_overwrite", false}};
    const QVariantMap options{{"target", "fbx"}, {"export_content", "animation"},
      {"file_organization", "per-clip"}, {"paired_file", fixtures + "/source.psk"}, {"pairing_policy", "reference-skeleton"}};
    QElapsedTimer elapsed; elapsed.start();
    service->startExport(inputs, scope, options, "{index}-{clip}.{ext}", "skip", {{"name", "Synthetic 55 outputs"}});
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && !service->job().value("id").toString().isEmpty(), 30000);
    const auto preparedMs = elapsed.elapsed();
    QTRY_VERIFY_WITH_TIMEOUT(!QStringList({"queued", "running", "planning"}).contains(service->job().value("state").toString()), 90000);
    QCOMPARE(service->job().value("state").toString(), QString("partially_succeeded"));
    const auto job = service->job();
    const auto items = job.value("items").toList(); QCOMPARE(items.size(), 55);
    int succeeded = 0, failed = 0;
    for (const auto &value : items) {
      const auto item = value.toMap();
      if (item.value("status") == "failed") {
        ++failed; QVERIFY(item.value("request").toMap().value("input").toString().endsWith("missing-animation.psa"));
        QVERIFY(!item.value("error").toMap().value("message").toString().isEmpty());
      } else {
        QCOMPARE(item.value("status").toString(), QString("succeeded")); ++succeeded;
        const auto path = item.value("result").toMap().value("committed_output").toString();
        const auto doc = formaview::skeletal::FbxDocument::read(std::filesystem::path(path.toStdWString()));
        QVERIFY(doc.data().meshes.empty()); QCOMPARE(doc.data().clips.size(), size_t(1));
        QVERIFY(doc.data().clips.front().end > doc.data().clips.front().start);
      }
    }
    QCOMPARE(succeeded, 54); QCOMPARE(failed, 1);
    const auto timing = job.value("timings").toMap();
    QVERIFY(timing.contains("first_output_ms"));
    QVERIFY(timing.value("first_output_ms").toLongLong() < timing.value("last_check_ms").toLongLong());
    evidence_["direct_55"] = QJsonObject::fromVariantMap(job);
    evidence_["direct_55_prepared_ms"] = preparedMs;
    evidence_["direct_55_total_ms"] = elapsed.elapsed();
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
#endif

  void scaledImageExports() {
    QTemporaryDir dir(root_ + "/scaled-XXXXXX");
    QVERIFY(dir.isValid());
    QImage input(17, 9, QImage::Format_RGBA8888);
    for (int y = 0; y < input.height(); ++y)
      for (int x = 0; x < input.width(); ++x) input.setPixelColor(x, y, QColor(x*10, y*20, 187, x < 8 ? 0 : 255));
    const auto source = dir.filePath("透明边缘.png");
    QVERIFY(input.save(source));
    desktop_->openPath(source);
    QTRY_COMPARE(desktop_->asset().value("path").toString(), source);
    auto *menu = window_->findChild<QObject *>("quickTextureExport");
    QVERIFY(menu && QMetaObject::invokeMethod(menu, "triggered"));
    const auto locate = []() -> QQuickWindow * {
      for (auto *w : QGuiApplication::topLevelWindows())
        if (w->objectName() == "quickExportWindow" && w->isVisible()) return qobject_cast<QQuickWindow *>(w);
      return nullptr;
    };
    QTRY_VERIFY(locate());
    auto *w = locate();
    const auto cleanup = qScopeGuard([&] { if (locate()) locate()->close(); });
    auto *choice = w->findChild<QObject *>("conversionResolution");
    QVERIFY(choice); QCOMPARE(choice->property("divisor").toInt(), 1);
    choice->setProperty("currentIndex", 1);
    QCOMPARE(choice->property("divisor").toInt(), 2);
    auto *output = w->findChild<QObject *>("conversionOutputRoot");
    QVERIFY(output); output->setProperty("text", dir.path());
    QVERIFY(QMetaObject::invokeMethod(output, "textEdited"));
    auto *start = w->findChild<QObject *>("createImagePlan");
    QVERIFY(start && QMetaObject::invokeMethod(start, "clicked"));
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 15000);
    const auto info = service->plan().value("items").toList().value(0).toMap().value("preflight").toMap();
    QCOMPARE(info.value("width").toInt(), 9);
    QCOMPARE(info.value("height").toInt(), 5);
    auto *ack = w->findChild<QObject *>("acknowledgeImageLosses");
    QVERIFY(ack); ack->setProperty("checked", true);
    auto *submit = w->findChild<QObject *>("submitImagePlan");
    QVERIFY(submit && QMetaObject::invokeMethod(submit, "clicked"));
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 15000);
    const auto actual = QImage(dir.filePath("透明边缘-converted.png")).convertToFormat(QImage::Format_RGBA8888);
    QCOMPARE(actual.size(), QSize(9,5));
    for (int y = 0; y < 5; ++y) for (int x = 0; x < 9; ++x)
      QCOMPARE(actual.pixel(x,y), input.pixel((2*x+1)*17/18, (2*y+1)*9/10));
    w->close();
    const auto previous = service->job().value("id");
    const QVariantMap scope{{"input_roots", QStringList{dir.path()}}, {"output_roots", QStringList{dir.path()}}};
    service->preflight({source}, scope, {{"target","png"},{"scale_divisor",2}}, "batch.{ext}", "skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 15000);
    service->submit(true);
    QTRY_VERIFY_WITH_TIMEOUT(service->job().value("id") != previous && service->job().value("state") == "succeeded", 15000);
    QCOMPARE(QImage(dir.filePath("batch.png")).convertToFormat(QImage::Format_RGBA8888), actual);
    QCOMPARE(QImage(source).convertToFormat(QImage::Format_RGBA8888), input);
  }

  void quickExportWorkflow() {
    try {
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace");
    QVERIFY(service && workspace);
    const auto findWindow = []() -> QQuickWindow * {
      for (auto *candidate : QGuiApplication::topLevelWindows())
        if (candidate->objectName() == "quickExportWindow" && candidate->isVisible())
          return qobject_cast<QQuickWindow *>(candidate);
      return nullptr;
    };
    const auto source = small_ + "/唯一图片.png";
    desktop_->openPath(source);
    QTRY_COMPARE(desktop_->asset().value("path").toString(), source);
    auto *shortcut = window_->findChild<QObject *>("quickTextureExport"); QVERIFY(shortcut);
    QVERIFY(QMetaObject::invokeMethod(shortcut, "triggered"));
    QTRY_VERIFY(findWindow());
    auto *quick = findWindow();
    const auto cleanup = qScopeGuard([&] { if (auto *w = findWindow()) w->close(); });
    QCOMPARE(quick->modality(), Qt::NonModal);
    QCOMPARE(workspace->property("currentPage").toString(), QString("assets"));
    QCOMPARE(quick->property("inputPath").toString(), source);
    auto *sourceReadout = quick->findChild<QQuickItem *>("quickExportSource"); QVERIFY(sourceReadout);
    auto *header = quick->findChild<QQuickItem *>("topBar"); QVERIFY(header);
    QTRY_VERIFY(sourceReadout->mapToScene({0, 0}).y() >= header->mapToScene({0, header->height()}).y());
    const auto field = [&](const char *name) { return quick->findChild<QQuickItem *>(name); };
    const auto edit = [&](const char *name, const QString &text) {
      auto *control = field(name); QVERIFY(control);
      QVERIFY(control->setProperty("text", text));
      QVERIFY(QMetaObject::invokeMethod(control, "textEdited"));
    };
    const auto click = [&](const char *name) {
      auto *control = field(name); QVERIFY(control && control->isEnabled());
      QVERIFY(QMetaObject::invokeMethod(control, "clicked"));
    };
    const auto output = root_ + "/quick-export"; QVERIFY(QDir().mkpath(output));
    edit("conversionOutputRoot", output);
    if (!workflowHeadless()) { QTest::qWait(100); QVERIFY(captureWindow(quick).save(root_ + "/quick-texture-settings.png")); }
    // Browsing remains possible and never changes the captured export input.
    desktop_->openPath(fixture_ + "/图片0.png");
    QTRY_COMPARE(desktop_->asset().value("path").toString(), fixture_ + "/图片0.png");
    QCOMPARE(quick->property("inputPath").toString(), source);
    click("createImagePlan");
    QTRY_VERIFY_WITH_TIMEOUT(quick->property("phase") == "job", 20000);
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 20000);
    QCOMPARE(workspace->property("currentPage").toString(), QString("assets"));
    const auto exported = service->job().value("items").toList().front().toMap().value("result").toMap().value("committed_output").toString();
    QCOMPARE(QImage(exported).convertToFormat(QImage::Format_RGBA8888), QImage(source).convertToFormat(QImage::Format_RGBA8888));
    evidence_["quick_texture"] = QJsonObject::fromVariantMap(service->job());
    const auto textureJob = service->job().value("id").toString();
    if (!workflowHeadless()) QVERIFY(captureWindow(quick).save(root_ + "/quick-texture-complete.png"));
    quick->close(); QTRY_VERIFY(!quick->isVisible());
    // Closing during asynchronous preparation cannot submit later in the background.
    const auto jobsBefore = service->jobs().size();
    QVERIFY(QMetaObject::invokeMethod(workspace, "openQuickExport", Q_ARG(QVariant, "texture")));
    QTRY_VERIFY(findWindow()); quick = findWindow();
    edit("conversionOutputRoot", output);
    click("createImagePlan");
    quick->close();
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy(), 20000);
    QTest::qWait(150);
    QCOMPARE(service->jobs().size(), jobsBefore);
    QCOMPARE(workspace->property("currentPage").toString(), QString("assets"));

#ifdef FORMAVIEW_MODEL_EXPORT
    const auto fixtures = requireFixture("FORMAVIEW_MODEL_EXPORT_FIXTURES");
    QVERIFY2(!fixtures.isEmpty(), "Synthetic ActorX fixtures are required for all quick export modes");
    QString inventoryFailedJob;
    for (const auto &mode : {QString("model"), QString("combined"), QString("animation")}) {
      const auto input = fixtures + (mode == "animation" ? "/source.psa" : "/source.psk");
      desktop_->openPath(input);
      QTRY_COMPARE_WITH_TIMEOUT(desktop_->asset().value("path").toString(), input, 20000);
      QVERIFY(QMetaObject::invokeMethod(workspace, "openQuickExport", Q_ARG(QVariant, mode == "animation" ? "animation" : "model")));
      QTRY_VERIFY(findWindow()); quick = findWindow();
      QCOMPARE(quick->modality(), Qt::NonModal);
      const auto destination = output + "/" + mode; QVERIFY(QDir().mkpath(destination));
      edit("conversionOutputRoot", destination);
      auto *content = field("modelExportContent"); QVERIFY(content);
      QCOMPARE(content->property("currentIndex").toInt(), mode == "animation" ? 2 : 1);
      if (mode == "combined") {
        content->setProperty("currentIndex", 0);
        QVERIFY(QMetaObject::invokeMethod(content, "activated", Q_ARG(int, 0)));
        edit("modelExportPaired", fixtures + "/source.psa");
      }
      if (mode == "animation") {
        // Invalid explicit pairing must block here; valid standalone PSA semantics
        // remain the same as the full conversion editor.
        edit("modelExportPaired", fixtures + "/missing-reference.psk");
        click("createImagePlan");
        QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "failed", 20000);
        QCOMPARE(quick->property("phase").toString(), QString("job"));
        QVERIFY(!service->job().value("items").toList().first().toMap().value("error").toMap().isEmpty());
        auto *jobError = quick->findChild<QObject *>("imageJobError");
        QVERIFY(jobError && !jobError->property("raw").toString().isEmpty());
        inventoryFailedJob = service->job().value("id").toString();
        QVERIFY(!inventoryFailedJob.isEmpty());
        click("quickExportEdit");
        edit("modelExportPaired", fixtures + "/source.psk");
      }
      if (!workflowHeadless()) { QTest::qWait(100); QVERIFY(captureWindow(quick).save(root_ + "/quick-" + mode + "-settings.png")); }
      click("createImagePlan");
      QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && quick->property("phase") == "job" &&
          !(QStringList{"queued", "running", "planning"}).contains(service->job().value("state").toString()), 30000);
      auto losses = false;
      for (const auto &item : service->job().value("items").toList())
        losses |= !item.toMap().value("preflight").toMap().value("losses").toList().isEmpty();
      if (losses) {
        click("retryImageJob");
        QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 20000);
        QCOMPARE(quick->property("phase").toString(), QString("preflight"));
        auto *submit = field("submitImagePlan"); QVERIFY(submit && !submit->isEnabled());
        auto *ack = field("acknowledgeImageLosses"); QVERIFY(ack);
        if (!workflowHeadless()) { QTest::qWait(100); QVERIFY(captureWindow(quick).save(root_ + "/quick-" + mode + "-losses.png")); }
        ack->setProperty("checked", true);
        click("submitImagePlan");
      }
      QTRY_VERIFY_WITH_TIMEOUT(quick->property("phase") == "job", 20000);
      QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 30000);
      for (const auto &value : service->job().value("items").toList()) {
        const auto path = value.toMap().value("result").toMap().value("committed_output").toString();
        const auto document = formaview::skeletal::FbxDocument::read(std::filesystem::path(path.toStdWString()));
        QCOMPARE(document.data().meshes.empty(), mode == "animation");
        QCOMPARE(document.data().clips.empty(), mode == "model");
      }
      evidence_["quick_" + mode] = QJsonObject::fromVariantMap(service->job());
      const auto ownId = service->job().value("id").toString();
      const auto ownItems = service->job().value("items");
      service->selectJob(textureJob);
      auto *pinned = quick->findChild<QObject *>("quickExportJob"); QVERIFY(pinned);
      QTRY_COMPARE(pinned->property("job").toMap().value("id").toString(), ownId);
      QCOMPARE(pinned->property("job").toMap().value("items"), ownItems);
      QCOMPARE(service->job().value("id").toString(), textureJob);
      QCOMPARE(service->jobSnapshot(ownId).value("items"), ownItems);
      const auto priorError = service->error();
      QVERIFY(service->jobSnapshot("unknown-quick-export-job").isEmpty());
      QCOMPARE(service->error(), priorError);
      {
        ImageJobs restored;
        restored.archivedJobs_.clear();
        restored.archivedJobs_[ownId] = service->jobSnapshot(ownId);
        QCOMPARE(restored.jobSnapshot(ownId).value("items"), ownItems);
        restored.archivedJobs_[ownId] = QVariantMap{{"deleted", true}};
        QVERIFY(restored.jobSnapshot(ownId).isEmpty());
      }
      if (!workflowHeadless()) QVERIFY(captureWindow(quick).save(root_ + "/quick-" + mode + ".png"));
      quick->close(); QTRY_VERIFY(!quick->isVisible());
    }
    // Close immediately after Export while preparation is still on the worker.
    // The captured submission must survive its nonmodal result window.
    const auto countBeforeClose = service->jobs().size();
    QVERIFY(QMetaObject::invokeMethod(workspace, "openQuickExport", Q_ARG(QVariant, "animation")));
    QTRY_VERIFY(findWindow()); quick = findWindow();
    const auto detachedOutput = output + "/detached"; QVERIFY(QDir().mkpath(detachedOutput));
    edit("conversionOutputRoot", detachedOutput);
    edit("modelExportPaired", fixtures + "/source.psk");
    click("createImagePlan");
    QCOMPARE(quick->property("phase").toString(), QString("direct"));
    quick->close(); QTRY_VERIFY(!quick->isVisible());
    QElapsedTimer detachedWait; detachedWait.start();
    const auto detachedDone = [&] { return !service->busy() && service->jobs().size() == countBeforeClose + 1 &&
        !QStringList({"queued", "running", "planning"}).contains(service->job().value("state").toString()); };
    while (!detachedDone() && detachedWait.elapsed() < 30000) QTest::qWait(100);
    QVERIFY2(detachedDone(), qPrintable(QString("busy=%1 jobs=%2 expected=%3 selected=%4 state=%5")
        .arg(service->busy()).arg(service->jobs().size()).arg(countBeforeClose + 1)
        .arg(service->job().value("id").toString()).arg(service->job().value("state").toString())));
    QVERIFY(!service->job().value("cancellation_requested").toBool());
    const auto failedSnapshot = service->jobSnapshot(inventoryFailedJob);
    QCOMPARE(failedSnapshot.value("state").toString(), QString("failed"));
    QVERIFY(!failedSnapshot.value("error").toMap().isEmpty());
    QVERIFY(service->job().value("state") == "succeeded" || service->job().value("state") == "failed");
    QCOMPARE(workspace->property("currentPage").toString(), QString("assets"));
    evidence_["quick_closed_submission"] = QJsonObject::fromVariantMap(service->job());
#endif
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void conversionPreservesSourceDirectories() {
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace");
    QVERIFY(service && workspace);
    const QString inputs = root_ + "/tree-input", output = root_ + "/tree-output";
    const QStringList folders{"人物/贴图", "道具/贴图"};
    QStringList paths;
    for (const auto &folder : folders) {
      QVERIFY(QDir().mkpath(inputs + "/" + folder));
      paths.append(inputs + "/" + folder + "/material.png");
      QImage im(8, 8, QImage::Format_RGBA8888);
      im.fill(paths.size() == 1 ? Qt::red : Qt::cyan);
      QVERIFY(im.save(paths.back()));
    }
    QVERIFY(QDir().mkpath(output));
    QVERIFY(QMetaObject::invokeMethod(workspace, "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "")));
    QTRY_VERIFY(item("conversionOutputRoot"));
    auto *ui = item("conversionWorkspace");
    QVERIFY(ui);
    auto *keepTree = item("preserveSourceDirectories");
    QVERIFY(keepTree);
    const auto close = qScopeGuard([ui, keepTree] {
      keepTree->setProperty("checked", false);
      ui->setProperty("initialized", false);
      QMetaObject::invokeMethod(ui, "close");
    });
    ui->setProperty("modelMode", false);
    service->setSourceInputs(paths);
    QTRY_COMPARE(service->sourcePaths(), paths);
    item("conversionOutputRoot")->setProperty("text", output);
    keepTree->setProperty("checked", true);
    QTRY_VERIFY(item("exportSourceRoot"));
    item("exportSourceRoot")->setProperty("text", inputs);
    auto *create = item("createImagePlan");
    QTRY_VERIFY(create && create->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(create, "clicked"));
    QTRY_VERIFY_WITH_TIMEOUT(service->plan().value("state") == "ready", 15000);
    QVERIFY(QDir(output).isEmpty());
    service->submit(true);
    QTRY_VERIFY_WITH_TIMEOUT(service->job().value("state") == "succeeded", 15000);
    for (const auto &folder : folders) {
      QImage read(output + "/" + folder + "/material-converted.png");
      QVERIFY(!read.isNull());
      QCOMPARE(read.size(), QSize(8, 8));
      QCOMPARE(read.pixelColor(0, 0), QColor(folder == folders.front() ? Qt::red : Qt::cyan));
    }
    QStringList models;
    for (const auto &folder : folders) {
      QFile obj(inputs + "/" + folder + "/triangle.obj");
      QVERIFY(obj.open(QIODevice::WriteOnly));
      const auto data = "v 0 0 0\nv " + QByteArray::number(models.size() + 1) + " 0 0\nv 0 1 0\nf 1 2 3\n";
      QCOMPARE(obj.write(data), data.size());
      models.append(obj.fileName());
    }
    QVERIFY(QMetaObject::invokeMethod(workspace, "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "model")));
    ui->setProperty("modelInputs", models);
    item("conversionNamingTemplate")->setProperty("text", "{name}.{ext}");
    QTRY_VERIFY(create->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(create, "clicked"));
    // OBJ has no axis or unit declaration. Review the coordinate assumption
    // through the same retry/approval flow offered for direct FBX exports.
    QTRY_COMPARE_WITH_TIMEOUT(service->job().value("state").toString(), QString("failed"), 15000);
    const auto items = service->job().value("items").toList();
    QCOMPARE(items.size(), 2);
    for (const auto &entry : items) {
      const auto losses = entry.toMap().value("preflight").toMap().value("losses").toList();
      QVERIFY(!losses.isEmpty());
      QCOMPARE(losses.first().toMap().value("code").toString(), QString("obj_coordinate_assumption"));
    }
    service->retry(service->job().value("id").toString());
    QTRY_COMPARE_WITH_TIMEOUT(service->plan().value("state").toString(), QString("ready"), 15000);
    service->submit(true);
    for (const auto &folder : folders)
      QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(output + "/" + folder + "/triangle.fbx").size() > 0, 15000);
    QTRY_COMPARE(service->job().value("state").toString(), QString("succeeded"));
  }
  void conversionEditorPlanBinding() {
    QTest::failOnWarning(QRegularExpression(".*DelegateModel::cancel.*"));
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace");
    QVERIFY(service && workspace);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("tasksVisible", false);
    const auto source = small_ + "/唯一图片.png";
    desktop_->navigate(small_);
    QTRY_VERIFY(desktop_->directory() == small_ && idle());
    desktop_->filter("", 0, 0);
    QTRY_VERIFY(idle());
    const auto index = static_cast<FileList *>(desktop_->files())->indexOf(source);
    QVERIFY(index >= 0);
    desktop_->select(index);
    QTRY_VERIFY(idle());
    QVERIFY(QMetaObject::invokeMethod(workspace, "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "")));
    const auto close = qScopeGuard([&] {
      if (auto *conversion = window_->findChild<QObject *>("conversionWorkspace"))
        QMetaObject::invokeMethod(conversion, "close");
    });
    QTRY_VERIFY(item("conversionOutputRoot"));
    auto *conversionSettings = window_->findChild<QObject *>("conversionSettings");
    auto *colour = window_->findChild<QObject *>("conversionColour");
    auto *transfer = window_->findChild<QObject *>("conversionTransfer");
    auto *exposure = window_->findChild<QObject *>("conversionExposure");
    QVERIFY(conversionSettings && colour && transfer && exposure);
    colour->setProperty("checked", true);
    transfer->setProperty("currentIndex", 1);
    exposure->setProperty("value", 100);
    colour->setProperty("checked", false);
    QVariant selectedOptions;
    QVERIFY(QMetaObject::invokeMethod(conversionSettings, "options", Q_RETURN_ARG(QVariant, selectedOptions)));
    QCOMPARE(selectedOptions.toMap().value("transfer").toString(), QString("preserve"));
    QCOMPARE(selectedOptions.toMap().value("exposure").toDouble(), 0.0);
    colour->setProperty("checked", true);
    QVERIFY(QMetaObject::invokeMethod(conversionSettings, "options", Q_RETURN_ARG(QVariant, selectedOptions)));
    QCOMPARE(selectedOptions.toMap().value("transfer").toString(), QString("linear_to_srgb"));
    QCOMPARE(selectedOptions.toMap().value("exposure").toDouble(), 1.0);
    colour->setProperty("checked", false);
    // Source validation/import runs on the control worker. The settings page
    // may be visible before its input list and naming example are published.
    QTRY_VERIFY_WITH_TIMEOUT(!service->importing(), 15000);
    QCOMPARE(service->sourcePaths(), QStringList{source});
    QCOMPARE(item("conversionPreflightStatus")->property("value").toString(), QString("待预检"));
    QVERIFY(item("conversionContentSource")->property("value").toString().contains("不套用预览"));
    QCOMPARE(item("conversionNamingExamples")->property("value").toString(), QString("唯一图片-converted.png"));
    const auto examples = service->nameExamples({source}, "{name}-converted.{ext}", "png", {});
    QCOMPARE(examples.value("names").toStringList(), QStringList{"唯一图片-converted.png"});
    QCOMPARE(service->nameExamples({source}, "{name}-{index}.{ext}", "png", {QVariantMap{{"target", "tiff"}}})
                 .value("names").toStringList(), QStringList{"唯一图片-1.tiff"});
    QVERIFY(!service->nameExamples({source}, "{name}_m{mip}.{ext}", "png", {}).value("error").toString().isEmpty());
    QVERIFY(!service->nameExamples({source}, "../{name}.{ext}", "png", {}).value("error").toString().isEmpty());
    const auto firstOutput = root_ + "/editor-plan-a";
    const auto secondOutput = root_ + "/editor-plan-b";
    QVERIFY(QDir().mkpath(firstOutput) && QDir().mkpath(secondOutput));
    auto editOutput = [&](const QString &path) {
      auto *field = item("conversionOutputRoot");
      QVERIFY(field);
      field->forceActiveFocus();
      QVERIFY(QMetaObject::invokeMethod(field, "selectAll"));
      QInputMethodEvent event;
      event.setCommitString(path);
      QCoreApplication::sendEvent(field, &event);
      QCOMPARE(field->property("text").toString(), path);
    };
    const auto click = [&](const char *name) {
      auto *control = item(name);
      QVERIFY(control && control->isEnabled());
      control->forceActiveFocus();
      QTest::qWait(30);
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
          control->mapToScene({control->width()/2, control->height()/2}).toPoint());
    };
    editOutput(firstOutput);
    click("createImagePlan");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 15000);
    const auto firstPlan = service->plan();
    const auto firstRequest = firstPlan.value("items").toList().front().toMap().value("request").toMap();
    const auto firstOptions = firstRequest.value("options").toMap();
    QCOMPARE(firstOptions.value("meaning").toString(), QString("data"));
    QCOMPARE(firstOptions.value("transfer").toString(), QString("preserve"));
    QCOMPARE(firstOptions.value("exposure").toDouble(), 0.0);
    QCOMPARE(firstRequest.value("input").toString(), source);
    QCOMPARE(firstRequest.value("output").toString(), firstOutput + "/唯一图片-converted.png");
    QCOMPARE(QFileInfo(firstRequest.value("output").toString()).fileName(), examples.value("names").toStringList().front());
    auto *ack = window_->findChild<QQuickItem *>("acknowledgeImageLosses");
    QVERIFY(ack);
    ack->setProperty("checked", true);
    click("editConversionSettings");
    QTRY_VERIFY(item("conversionOutputRoot"));
    editOutput(secondOutput);
    QTRY_VERIFY(service->plan().isEmpty());
    QVERIFY(!ack->property("checked").toBool());
    const auto jobCount = service->jobs().size();
    service->submit(true);
    QCOMPARE(service->jobs().size(), jobCount);
    click("createImagePlan");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 15000);
    QVERIFY(service->plan().value("id") != firstPlan.value("id"));
    const auto request = service->plan().value("items").toList().front().toMap().value("request").toMap();
    QCOMPARE(request.value("input").toString(), source);
    QCOMPARE(request.value("output").toString(), secondOutput + "/唯一图片-converted.png");
    QVERIFY(!QFile::exists(firstRequest.value("output").toString()));
    QVERIFY(!QFile::exists(request.value("output").toString()));
    click("submitImagePlan");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 15000);
    QCOMPARE(QImage(request.value("output").toString()).pixelColor(0, 0), QColor(Qt::cyan));
    QVERIFY(!QFile::exists(firstRequest.value("output").toString()));
    evidence_["conversion_editor_binding"] = QJsonObject{{"before", QJsonObject::fromVariantMap(firstRequest)}, {"submitted", QJsonObject::fromVariantMap(request)}};
    // Opening directly on Preflight or Jobs must invalidate a plan whose
    // selected inputs changed, just as opening the Settings page does.
    for (const auto page : {1, 2}) {
      const auto plannedInputs = desktop_->selectedImages();
      service->preflight(plannedInputs,
          {{"input_roots", QStringList{desktop_->directory()}}, {"output_roots", QStringList{secondOutput}}, {"allow_overwrite", false}},
          {{"target", "png"}}, "{name}-changed-selection.{ext}", "skip");
      QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 15000);
      auto *conversion = window_->findChild<QObject *>("conversionWorkspace");
      QVERIFY(conversion);
      QVERIFY(QMetaObject::invokeMethod(conversion, "close"));
      const auto selectedPath = page == 1 ? fixture_ + "/图片0.png" : source;
      desktop_->navigate(QFileInfo(selectedPath).absolutePath());
      QTRY_VERIFY(idle() && desktop_->directory() == QFileInfo(selectedPath).absolutePath());
      const auto selectedIndex = static_cast<FileList *>(desktop_->files())->indexOf(selectedPath);
      QVERIFY(selectedIndex >= 0);
      desktop_->select(selectedIndex);
      QTRY_COMPARE(desktop_->selectedImages(), QStringList{selectedPath});
      QVERIFY(QMetaObject::invokeMethod(workspace, "openConversion", Q_ARG(QVariant, page), Q_ARG(QVariant, "")));
      QTRY_VERIFY_WITH_TIMEOUT(!service->importing(), 15000);
      QCOMPARE(service->sourcePaths(), QStringList{selectedPath});
      QTRY_VERIFY(service->plan().isEmpty());
      QCOMPARE(item("conversionSteps")->property("currentIndex").toInt(), page);
      const auto count = service->jobs().size();
      service->submit(true);
      QCOMPARE(service->jobs().size(), count);
    }
  }

  void realFbxPreparationGuiCancel() {
#ifdef FORMAVIEW_MODEL_EXPORT
    const auto source = qEnvironmentVariable("FORMAVIEW_REAL_FBX");
    if (source.isEmpty()) QSKIP("Set FORMAVIEW_REAL_FBX to run the real-asset GUI cancellation check");
    QVERIFY(QFileInfo(source).isFile());
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace");
    QVERIFY(service && workspace);
    desktop_->openPath(source);
    QTRY_COMPARE_WITH_TIMEOUT(desktop_->asset().value("path").toString(), source, 30000);
    for (const auto &preset : {QString("model"), QString("animation")}) {
      QVERIFY(QMetaObject::invokeMethod(workspace, "openQuickExport", Q_ARG(QVariant, preset)));
      QQuickWindow *quick = nullptr;
      QTRY_VERIFY([&] { for (auto *w : QGuiApplication::topLevelWindows())
        if (w->objectName() == "quickExportWindow" && w->isVisible()) {
          quick = qobject_cast<QQuickWindow *>(w); return quick != nullptr;
        } return false; }());
      const auto cleanup = qScopeGuard([&] { quick->close(); });
      const auto output = root_ + "/real-preparation-" + preset;
      QVERIFY(QDir().mkpath(output));
      auto *field = quick->findChild<QQuickItem *>("conversionOutputRoot"); QVERIFY(field);
      field->setProperty("text", output);
      QVERIFY(QMetaObject::invokeMethod(field, "textEdited"));
      const auto before = service->jobs().size();
      auto *start = quick->findChild<QQuickItem *>("createImagePlan"); QVERIFY(start);
      QVERIFY(QMetaObject::invokeMethod(start, "clicked"));
      QElapsedTimer deadline; deadline.start();
      while (service->busy() && service->preparation().value("stage") != "inspect" && deadline.elapsed() < 10000)
        QTest::qWait(1);
      QVERIFY(service->busy());
      QCOMPARE(service->preparation().value("stage").toString(), QString("inspect"));
      auto *cancel = quick->findChild<QQuickItem *>("cancelExportPreparation");
      QVERIFY(cancel && cancel->isVisible() && cancel->isEnabled());
      const auto preparation = service->preparation();
      // Click the real QML control while the real worker reads this asset.
      QTest::mouseClick(quick, Qt::LeftButton, Qt::NoModifier,
          cancel->mapToScene(QPointF(cancel->width()/2, cancel->height()/2)).toPoint());
      QVERIFY(service->preparation().value("cancellation_requested").toBool());
      QVERIFY(captureWindow(quick).save(root_ + "/real-preparation-" + preset + "-cancelling.png"));
      QTRY_VERIFY_WITH_TIMEOUT(!service->busy(), 60000);
      QTRY_COMPARE(quick->property("phase").toString(), QString("settings"));
      QVERIFY2(service->error().startsWith("cancelled:"), qPrintable(service->error()));
      QCOMPARE(service->jobs().size(), before);
      QVERIFY(QDir(output).entryList({"*.fbx"}, QDir::Files).isEmpty());
      evidence_["real_preparation_cancel_" + preset] = QJsonObject{
        {"input", source}, {"before_cancel", QJsonObject::fromVariantMap(preparation)},
        {"error", service->error()}, {"jobs_before", before}, {"jobs_after", service->jobs().size()},
        {"generated_fbx", 0}, {"cancel_elapsed_ms", deadline.elapsed()}};
      QVERIFY(captureWindow(quick).save(root_ + "/real-preparation-" + preset + "-cancelled.png"));
      quick->close();
    }
#endif
  }
  void exitConfirmationAboveQuickExport() {
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    auto *workspace = item("workspace");
    QVERIFY(service && workspace);
    desktop_->openPath(small_ + "/唯一图片.png");
    QTRY_COMPARE(desktop_->asset().value("path").toString(), small_ + "/唯一图片.png");
    QVERIFY(QMetaObject::invokeMethod(workspace, "openQuickExport", Q_ARG(QVariant, "texture")));
    QQuickWindow *quick = nullptr;
    QTRY_VERIFY([&] { for (auto *w : QGuiApplication::topLevelWindows())
      if (w->objectName() == "quickExportWindow" && w->isVisible()) {
        quick = qobject_cast<QQuickWindow *>(w); return quick != nullptr;
      } return false; }());
    const auto cleanup = qScopeGuard([&] { service->busy_ = false; emit service->changed(); quick->close(); });
    service->busy_ = true; emit service->changed();
    bool accepted = true;
    QVERIFY(QMetaObject::invokeMethod(workspace, "requestWindowClose", Q_RETURN_ARG(bool, accepted)));
    QVERIFY(!accepted);
    auto *dialog = window_->findChild<QObject *>("activeWorkExitDialog"); QVERIFY(dialog);
    QTRY_VERIFY(dialog->property("visible").toBool());
    QTRY_VERIFY(!quick->isVisible());
    QVERIFY(service->busy());
    QVERIFY(captureWindow(window_).save(root_ + "/exit-confirmation-unobscured.png"));
    QVERIFY(QMetaObject::invokeMethod(dialog, "reject"));
    QTRY_VERIFY(quick->isVisible());
    QVERIFY(service->busy());
    QCOMPARE(quick->property("phase").toString(), QString("settings"));
    evidence_["exit_confirmation_preserves_export_window_and_work"] = true;
  }
  void imageActionErrorDismissal() {
    ImageJobs jobs;
    jobs.error_ = "Cancel active work before changing its access scope";
    jobs.job_ = {{"id", "failed-job"}, {"state", "failed"},
                 {"error", QVariantMap{{"code", "io"}, {"message", "Cannot write output"}}}};
    const auto failedJob = jobs.job();
    QSignalSpy changes(&jobs, &ImageJobs::changed);
    jobs.dismissError();
    QVERIFY(jobs.error().isEmpty());
    QCOMPARE(jobs.job(), failedJob);
    QCOMPARE(changes.size(), 1);
    jobs.dismissError();
    QCOMPARE(changes.size(), 1);
    jobs.startExport({}, {}, {{"target", "invalid"}}, "{name}.{ext}", "skip");
    QVERIFY(!jobs.error().isEmpty());
    QCOMPARE(changes.size(), 2);
    QCOMPARE(jobs.job(), failedJob);
  }
  void imageQueuedPreparationCancel() {
    const auto source = root_ + "/queued-cancel.png";
    QImage image(4, 4, QImage::Format_RGBA8888); image.fill(Qt::red);
    QVERIFY(image.save(source));
    const auto output = root_ + "/queued-cancel-output";
    QVERIFY(QDir().mkpath(output));
    const QVariantMap scope{{"input_roots", QStringList{root_}},
                            {"output_roots", QStringList{output}}};
    for (const bool inspect : {false, true}) {
      ImageJobs jobs;
      std::atomic<bool> entered{}, release{};
      const auto unblock = qScopeGuard([&] { release = true; jobs.control_.shutdown(); });
      formaview::TaskRequest hold;
      hold.work = [&](std::stop_token stop) {
        entered = true;
        while (!release && !stop.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return formaview::TaskResult{};
      };
      QVERIFY(jobs.control_.submit(std::move(hold)).task);
      QTRY_VERIFY(entered.load());
      if (inspect) jobs.inspectModelInputs({source}, scope, {});
      else jobs.preflight({source}, scope, {{"target", "png"}}, "{name}.{ext}", "skip");
      QVERIFY(jobs.busy());
      QTest::qWait(250); // The preparation must remain observable without a service yet.
      jobs.cancelPreparation();
      QTRY_VERIFY_WITH_TIMEOUT(!jobs.busy(), 5000);
      QVERIFY(!jobs.error().isEmpty());
      QCOMPARE(jobs.control_.stats().queued, std::size_t(0));
    }
    evidence_["queued_preflight_and_inspection_cancel"] = "passed";
  }
  void imageHistoryBeyondTwoPages() {
    const auto journal = root_ + "/history-three-pages";
    QVERIFY(QDir().mkpath(journal));
    for (int i = 0; i < 205; ++i) {
      const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
      QFile f(journal + '/' + id + ".json");
      QVERIFY(f.open(QIODevice::WriteOnly));
      const auto data = QJsonDocument(QJsonObject{{"version", 1}, {"id", id},
          {"kind", "job"}, {"state", "succeeded"}, {"items", QJsonArray{}}}).toJson();
      QCOMPARE(f.write(data), data.size());
    }
    ImageJobs jobs;
    jobs.archivedJobs_.clear();
    jobs.historyPath_ = root_ + "/history-three-pages.json";
    const std::filesystem::path path(journal.toStdWString());
    formaview::AccessScope scope;
    scope.input_roots = {path}; scope.output_roots = {path};
    jobs.service_ = std::make_shared<formaview::imaging::ImageBatchService>(scope, path);
    jobs.poll();
    QCOMPARE(jobs.jobs().size(), 205);
    QCOMPARE(jobs.archivedJobs_.size(), 205);
    QVERIFY(!jobs.activeJobs());
    evidence_["image_history_three_pages"] = "passed";
  }
  void imageHistoryPersistence() {
    const auto path = root_ + "/history-pressure.json";
    const auto read = [](const QString &p) {
      QFile f(p);
      return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object().toVariantMap() : QVariantMap{};
    };
    {
      ImageJobs jobs; jobs.historyPath_ = path;
      std::atomic<bool> entered{}, release{};
      const auto unblock = qScopeGuard([&] { release = true; jobs.control_.shutdown(); });
      formaview::TaskRequest hold;
      hold.work = [&](std::stop_token stop) {
        entered = true;
        while (!release && !stop.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return formaview::TaskResult{};
      };
      QVERIFY(jobs.control_.submit(std::move(hold)).task);
      QTRY_VERIFY(entered.load());
      for (int i = 0; i < 4; ++i) {
        formaview::TaskRequest filler;
        filler.work = [](std::stop_token) { return formaview::TaskResult{}; };
        QVERIFY(jobs.control_.submit(std::move(filler)).task);
      }
      jobs.archivedJobs_ = {{"batch-one", QVariantMap{{"state", "succeeded"}}}};
      jobs.saveHistory();
      jobs.archivedJobs_["batch-two"] = QVariantMap{{"state", "succeeded"}};
      jobs.saveHistory();
      release = true;
      QTRY_COMPARE_WITH_TIMEOUT(read(path), jobs.archivedJobs_, 10000);
    }
    const auto closingPath = root_ + "/history-close.json";
    {
      auto jobs = std::make_unique<ImageJobs>(); jobs->historyPath_ = closingPath;
      std::atomic<bool> entered{};
      const auto stop = qScopeGuard([&] { if (jobs) jobs->control_.shutdown(); });
      formaview::TaskRequest hold;
      hold.work = [&](std::stop_token token) {
        entered = true;
        while (!token.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return formaview::TaskResult{};
      };
      QVERIFY(jobs->control_.submit(std::move(hold)).task);
      QTRY_VERIFY(entered.load());
      jobs->archivedJobs_ = {{"closed-batch", QVariantMap{{"state", "succeeded"}}}};
      jobs->saveHistory();
      jobs.reset();
      QVERIFY(read(closingPath).contains("closed-batch"));
    }
    {
      ImageJobs jobs; jobs.historyPath_ = root_ + "/history-error.json";
      QVERIFY(QDir().mkpath(jobs.historyPath_)); // A directory cannot be replaced as a file.
      jobs.archivedJobs_ = {{"retry-batch", QVariantMap{{"state", "succeeded"}}}};
      jobs.saveHistory();
      QTRY_VERIFY_WITH_TIMEOUT(!jobs.error().isEmpty(), 10000);
      QVERIFY(QDir().rmdir(jobs.historyPath_));
      jobs.saveHistory();
      QTRY_COMPARE_WITH_TIMEOUT(read(jobs.historyPath_), jobs.archivedJobs_, 10000);
      QTRY_VERIFY(jobs.error().isEmpty());
    }
    evidence_["history_pressure_close_and_error"] = "passed";
  }
  void archivedTaskControls() {
    const auto previous = qgetenv("FORMAVIEW_IMAGE_STATE_ROOT");
    const auto restore = qScopeGuard([&] { qputenv("FORMAVIEW_IMAGE_STATE_ROOT", previous); });
    const auto directory = root_ + "/archived-controls";
    QVERIFY(QDir().mkpath(directory));
    qputenv("FORMAVIEW_IMAGE_STATE_ROOT", directory.toUtf8());
    const auto completed = directory + "/completed.png", pending = directory + "/exact-name.png";
    QVERIFY(QFile::copy(small_ + "/唯一图片.png", completed));
    const auto rawRequest = [&](const QString &output) {
      QVariantList channels;
      for (const auto *channel : {"R", "G", "B", "A"})
        channels.append(QVariantMap{{"source", channel}, {"destination", channel}});
      return QVariantMap{{"input", small_ + "/唯一图片.png"}, {"output", output},
                         {"options", QVariantMap{{"target", "png"}, {"channels", channels}, {"alpha_channel", "A"}, {"source_alpha", "straight"}}}, {"conflict", "skip"}};
    };
    const QVariantMap old{{"id", "old-batch"}, {"name", "恢复测试"}, {"category", "image"},
      {"state", "partially_succeeded"}, {"archived", true},
      {"items", QVariantList{QVariantMap{{"status", "succeeded"}, {"request", rawRequest(completed)}},
                             QVariantMap{{"status", "pending"}, {"request", rawRequest(pending)}}}}};
    QFile history(directory + "/desktop-history.json"); QVERIFY(history.open(QIODevice::WriteOnly));
    history.write(QJsonDocument(QJsonObject{{"old-batch", QJsonObject::fromVariantMap(old)}}).toJson()); history.close();
    QString newId;
    {
      ImageJobs jobs;
      QCOMPARE(jobs.job().value("state").toString(), QString("interrupted"));
      jobs.retry("old-batch");
      QTRY_VERIFY2_WITH_TIMEOUT(!jobs.busy() && jobs.plan().value("state") == "ready", qPrintable(jobs.error()), 15000);
      QCOMPARE(jobs.plan().value("items").toList().size(), 1);
      jobs.submit(true);
      QTRY_VERIFY2_WITH_TIMEOUT(!jobs.busy() && jobs.job().value("state") == "succeeded", qPrintable(jobs.error()), 15000);
      QVERIFY(QFileInfo::exists(pending)); QVERIFY(QFileInfo::exists(completed));
      newId = jobs.job().value("id").toString();
      jobs.removeJob(newId); jobs.removeJob("old-batch");
      QVERIFY(jobs.jobs().isEmpty()); jobs.poll(); QVERIFY(jobs.jobs().isEmpty());
    }
    ImageJobs restored;
    QVERIFY(restored.jobs().isEmpty());
    QVERIFY(QFileInfo::exists(pending)); QVERIFY(QFileInfo::exists(completed));
  }
  void imageJobsCancelAndShutdown() {
    const auto input = root_ + "/shutdown-input";
    QVERIFY(QDir().mkpath(input));
    QImage image(2048, 2048, QImage::Format_RGBA8888);
    image.fill(QColor(73, 127, 201, 255));
    const auto source = input + "/source.png";
    QVERIFY(image.save(source));
    QStringList inputs;
    for (auto i = 0; i < 16; ++i) inputs.append(source);
    QJsonArray observed;
    for (const auto &mode : {QString("cancel"), QString("shutdown")}) {
      const auto output = root_ + "/jobs-" + mode;
      QVERIFY(QDir().mkpath(output));
      const QVariantMap scope{{"input_roots", QStringList{input}},
                              {"output_roots", QStringList{output}},
                              {"allow_overwrite", false}};
      auto jobs = std::make_unique<ImageJobs>();
      jobs->preflight(inputs, scope, {{"target", "png"}, {"png_compression", 9}}, "item-{index}.{ext}", "skip");
      QTRY_VERIFY_WITH_TIMEOUT(!jobs->busy() && jobs->plan().value("state") == "ready", 30000);
      jobs->submit(true);
      QTRY_VERIFY_WITH_TIMEOUT(!jobs->busy() && jobs->job().value("state") == "running", 15000);
      const auto id = jobs->job().value("id").toString();
      QVERIFY(!id.isEmpty());
      if (mode == "cancel") {
        jobs->cancel("job", id);
        QTRY_VERIFY(jobs->job().value("cancellation_requested").toBool());
        QTRY_VERIFY_WITH_TIMEOUT((!QStringList{"queued", "running"}.contains(jobs->job().value("state").toString())), 15000);
        QVERIFY((QStringList{"cancelled", "partially_succeeded"}.contains(jobs->job().value("state").toString())));
        const auto entries = jobs->job().value("items").toList();
        QVERIFY(std::any_of(entries.cbegin(), entries.cend(), [](const auto &entry) { return entry.toMap().value("status") == "cancelled"; }));
      }
      QElapsedTimer closing;
      closing.start();
      jobs.reset();
      const auto closeMs = closing.elapsed();
      ImageJobs recovered;
      recovered.configureScope(scope);
      QTRY_VERIFY_WITH_TIMEOUT(!recovered.busy() && recovered.error().isEmpty(), 15000);
      recovered.selectJob(id);
      QTRY_COMPARE(recovered.job().value("id").toString(), id);
      const auto state = recovered.job().value("state").toString();
      QVERIFY2((QStringList{"cancelled", "partially_succeeded", "interrupted"}.contains(state)), qPrintable(state));
      const auto entries = recovered.job().value("items").toList();
      QVERIFY(std::any_of(entries.cbegin(), entries.cend(), [](const auto &entry) {
        return QStringList{"cancelled", "interrupted"}.contains(entry.toMap().value("status").toString());
      }));
      const auto outputs = QDir(output).entryList(QDir::Files);
      QTest::qWait(200);
      QCOMPARE(QDir(output).entryList(QDir::Files), outputs);
      observed.append(QJsonObject{{"mode", mode}, {"job", QJsonObject::fromVariantMap(recovered.job())},
                                 {"observed_close_ms", closeMs}, {"output_count", outputs.size()}});
    }
    evidence_["cancel_and_normal_shutdown"] = observed;
  }

  void approvedWorkspaceFidelity() {
#ifdef FORMAVIEW_IMAGE_UI
    auto *workspace = item("workspace");
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(workspace && service);
    const auto restoreWorkspace = qScopeGuard([&] {
      if (auto *conversion = window_->findChild<QObject *>("conversionWorkspace"))
        QMetaObject::invokeMethod(conversion, "close");
      workspace->setProperty("settingsVisible", false);
      workspace->setProperty("tasksVisible", false);
      workspace->setProperty("focusMode", false);
      window_->resize(1600,900);
      desktop_->setLanguage("zh-CN");
    });
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("focusMode", false);
    desktop_->preference("fileWidth", 236);
    desktop_->preference("filesVisible", true);
    desktop_->preference("thumbnails", false);
    desktop_->navigate(small_);
    QTRY_VERIFY(idle());
    desktop_->filter("", 0, 0);
    QTRY_VERIFY(idle());
    const auto source = small_ + "/唯一图片.png";
    const auto index = static_cast<FileList *>(desktop_->files())->indexOf(source);
    QVERIFY(index >= 0);
    desktop_->select(index);
    QTRY_VERIFY(idle());
    desktop_->openPath(source);
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QTRY_VERIFY(session->available() && !session->busy());
    auto click = [&](QQuickItem *control) {
      QVERIFY(control && control->isVisible() && control->isEnabled());
      control->forceActiveFocus(Qt::TabFocusReason);
      QTest::qWait(80);
      const auto point = control->mapToScene({control->width()/2, control->height()/2});
      QVERIFY(QRectF(0, 0, window_->width(), window_->height()).contains(point));
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, point.toPoint());
      QTest::qWait(60);
    };
    auto clickConvert = [&] {
      window_->requestActivate();
      QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
      // Leaving focus mode makes the navigation rail visible and relayouts
      // it. Wait for a rendered frame before sampling pointer coordinates.
      QSignalSpy rendered(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY_WITH_TIMEOUT(!rendered.isEmpty(), 5000);
      auto *button = item("workspaceTab-conversion");
      QVERIFY(button);
      QSignalSpy activated(button, SIGNAL(clicked()));
      QVERIFY(activated.isValid());
      const auto diagnose = qScopeGuard([&] {
        if (activated.isEmpty()) {
          qWarning() << "Fidelity conversion input missed" << button->mapToScene({0,0})
                     << "active window" << window_->isActive();
          save("fidelity-conversion-input-missed");
        }
      });
      click(button);
      QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, 2000);
    };
    auto bounds = [](QQuickItem *control) {
      const auto point = control->mapToScene({0, 0});
      return QJsonObject{{"x",point.x()}, {"y",point.y()}, {"width",control->width()}, {"height",control->height()}};
    };
    QJsonArray frames;
    auto capture = [&](const QString &name) {
      QTest::qWait(100);
      const auto image = captureWindow(window_);
      QVERIFY(image.save(root_ + "/" + name + ".png"));
      QJsonObject frame{{"name", name}, {"logical_width", window_->width()}, {"logical_height", window_->height()}, {"dpr", window_->devicePixelRatio()}, {"physical_width", image.width()}, {"physical_height", image.height()}, {"source", source}, {"font", QGuiApplication::font().family()}};
      for (const auto *region : {"topBar", "statusBar", "filesPane", "previewPane", "inspectorPane", "conversionSources", "conversionContent", "conversionEncoding", "conversionFooter"})
        if (auto *control = item(region)) frame[region] = bounds(control);
      frames.append(frame);
    };
    for (const auto &size : {QSize(1600,900), QSize(1000,800)}) {
      window_->resize(size);
      QTRY_COMPARE(window_->size(), size);
      for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
        desktop_->setLanguage(language);
        const auto suffix = QString::number(size.width()) + "-" + language;
        QTest::qWait(100);
        QVERIFY(item("topBar") && item("statusBar"));
        QCOMPARE(qRound(item("topBar")->height()), 60);
        QCOMPARE(qRound(item("statusBar")->height()), 28);
        QCOMPARE(qRound(item("inspectorPane")->width()), size.width() == 1600 ? 340 : 300);
        if (size.width() == 1600) QCOMPARE(qRound(item("filesPane")->width()), 236);
        else QVERIFY(!item("filesPane"));
        QVERIFY(!item("pixelToggle")->property("checked").toBool());
        capture("fidelity-image-" + suffix);
        click(item("applicationMenuButton"));
        click(item("appMenuEntry"));
        capture("fidelity-menu-" + suffix);
        QTest::keyClick(window_, Qt::Key_Escape);
        QTest::keyClick(window_, Qt::Key_Escape);
        if (size.width() == 1000) {
          click(item("fileRail"));
          QTRY_VERIFY(item("address"));
          capture("fidelity-drawer-" + suffix);
          QTest::keyClick(window_, Qt::Key_Escape);
          QTest::keyClick(window_, Qt::Key_Escape);
          QTRY_VERIFY(!item("address"));
        }
        workspace->setProperty("focusMode", true);
        QTest::qWait(80);
        QVERIFY(!item("inspectorPane"));
        capture("fidelity-focus-" + suffix);
        workspace->setProperty("focusMode", false);
        clickConvert();
        QTRY_VERIFY(item("conversionSteps"));
        item("conversionSteps")->setProperty("currentIndex", 0);
        QTRY_VERIFY(item("conversionOutputRoot"));
        QVERIFY(!item("previewPane"));
        auto *output = item("conversionOutputRoot");
        const auto destination = root_ + "/fidelity-output-" + suffix;
        QVERIFY(QDir().mkpath(destination));
        output->setProperty("text", destination);
        QTest::qWait(80);
        // Earlier keyboard navigation can leave the settings scrolled. This
        // assertion compares the top-aligned layout, so establish that view.
        auto *settingsScroll = item("conversionSettingsScroll");
        QVERIFY(settingsScroll);
        auto *settingsContent = qvariant_cast<QQuickItem *>(settingsScroll->property("contentItem"));
        QVERIFY(settingsContent);
        settingsContent->setProperty("contentY", 0);
        QTest::qWait(60);
        auto *left = item("conversionSources");
        auto *right = item("conversionSummary");
        QVERIFY(left && right);
        const auto leftPoint = left->mapToScene({0,0});
        const auto rightPoint = right->mapToScene({0,0});
        qInfo() << "fidelity alignment" << leftPoint << rightPoint
                << item("conversionSettingsScroll")->property("contentItem");
        QVERIFY(qAbs(leftPoint.y() - rightPoint.y()) < 2);
        QVERIFY(rightPoint.x() > leftPoint.x() + left->width());
        QVERIFY(rightPoint.x() + right->width() <= size.width() - 20);
        auto *footer = item("conversionFooter");
        QVERIFY(footer);
        QVERIFY(footer->mapToScene({0,footer->height()}).y() < size.height() - 25);
        QVERIFY(!item("conversionQuantize"));
        QVERIFY(item("conversionAlphaAction"));
        capture("fidelity-settings-" + suffix);
        click(item("conversionAdvancedSettings"));
        auto *advanced = item("conversionAdvanced");
        auto *scroll = item("conversionSettingsScroll");
        QVERIFY(advanced && scroll);
        // Narrow windows legitimately scroll the optional section below the footer.
        // Keyboard focus must reveal it before pointer activation is attempted.
        advanced->forceActiveFocus();
        QTRY_VERIFY(advanced->mapToScene({0, advanced->height()}).y() <=
                    scroll->mapToScene({0, scroll->height()}).y() + 1);
        QSignalSpy expandedClick(advanced, SIGNAL(clicked()));
        click(advanced);
        QCOMPARE(expandedClick.count(), 1);
        QTRY_VERIFY(item("conversionAdvanced")->property("checked").toBool());
        auto *lastRule = item("conversionMetadata");
        QVERIFY(lastRule);
        lastRule->forceActiveFocus();
        QTRY_VERIFY(lastRule->mapToScene({0, lastRule->height()}).y() <=
                    scroll->mapToScene({0, scroll->height()}).y() + 1);
        capture("fidelity-rule-focus-" + suffix);
        advanced->forceActiveFocus();
        QTRY_VERIFY(advanced->mapToScene({0, 0}).y() >= scroll->mapToScene({0, 0}).y());
        click(item("conversionAdvanced"));
        item("conversionAdvancedSettings")->setProperty("checked", false);
        auto *scrollContent = qvariant_cast<QQuickItem *>(scroll->property("contentItem"));
        QVERIFY(scrollContent);
        scrollContent->setProperty("contentY", 0);
        QTest::qWait(60);
        auto *target = item("conversionTarget");
        click(target);
        capture("fidelity-choice-" + suffix);
        QTest::keyClick(window_, Qt::Key_Escape);
        QVERIFY(item("conversionOutputRoot"));
        click(item("createImagePlan"));
        QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 15000);
        capture("fidelity-preflight-" + suffix);
        click(item("editConversionSettings"));
        QTRY_VERIFY(item("conversionOutputRoot"));
        // Leaving/re-entering the workspace preserves settings and the current plan.
        QTest::keyClick(window_, Qt::Key_Escape);
        QTRY_VERIFY(item("previewPane"));
        clickConvert();
        QTRY_VERIFY(item("conversionOutputRoot"));
        QCOMPARE(item("conversionOutputRoot")->property("text").toString(), destination);
        QCOMPARE(service->plan().value("state").toString(), QString("ready"));
        auto *field = item("conversionOutputRoot");
        field->forceActiveFocus();
        QTest::keyClick(window_, Qt::Key_End);
        QTest::keyClick(window_, Qt::Key_X);
        QTRY_VERIFY(service->plan().isEmpty());
        QTest::keyClick(window_, Qt::Key_Backspace);
        QCOMPARE(field->property("text").toString(), destination);
        click(item("createImagePlan"));
        QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 15000);
        if (auto *ack = item("acknowledgeImageLosses")) click(ack);
        click(item("submitImagePlan"));
        QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "succeeded", 15000);
        capture("fidelity-jobs-" + suffix);
        QTest::keyClick(window_, Qt::Key_Escape);
        QTRY_VERIFY(item("previewPane"));
        QVERIFY(item("workspaceTab-conversion")->hasActiveFocus());
      }
    }
    window_->resize(1600,900);
    desktop_->setLanguage("zh-CN");
    evidence_["visual_fidelity"] = frames;
#else
    QSKIP("Image UI is not compiled into this build");
#endif
  }

  void imageConversionGuiLifecycle() {
    try {
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(service);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("focusMode", false);
    desktop_->navigate(small_);
    QTRY_COMPARE(desktop_->directory(), small_);
    QTRY_VERIFY(idle());
    desktop_->filter("", 0, 0);
    QTRY_VERIFY(idle());
    const auto source = small_ + "/唯一图片.png";
    const auto index =
        static_cast<FileList *>(desktop_->files())->indexOf(source);
    QVERIFY(index >= 0);
    desktop_->select(index);
    QTRY_VERIFY(idle());
    QCOMPARE(desktop_->selectedImages(), QStringList{source});
    const auto output = root_ + "/gui-conversion-output";
    QVERIFY(QDir().mkpath(output));
    QPointer<QQuickItem> open = item("workspaceTab-conversion");
    QVERIFY(open);
    QTest::mouseClick(
        window_, Qt::LeftButton, Qt::NoModifier,
        open->mapToScene(QPointF(open->width() / 2, open->height() / 2))
            .toPoint());
    auto find = [&](const QString &name) -> QQuickItem * {
      const auto list = visualItems(window_->contentItem(), name);
      return list.isEmpty() ? nullptr : list.front();
    };
    QTRY_VERIFY(find("conversionSteps"));
    find("conversionSteps")->setProperty("currentIndex", 0);
    QTRY_VERIFY(find("conversionOutputRoot"));
    const auto closePopup =
        qScopeGuard([popup = QPointer<QObject>(
                         window_->findChild<QObject *>("conversionWorkspace"))] {
          if (popup)
            QMetaObject::invokeMethod(popup, "close");
        });
    auto *outputField = find("conversionOutputRoot");
    outputField->forceActiveFocus();
    QMetaObject::invokeMethod(outputField, "selectAll");
    QInputMethodEvent outputCommit;
    outputCommit.setCommitString(output);
    QCoreApplication::sendEvent(outputField, &outputCommit);
    QCOMPARE(outputField->property("text").toString(), output);
    save("conversion-settings-zh-CN");
    auto *create = find("createImagePlan");
    QVERIFY(create);
    QVERIFY(create->isEnabled());
    QTest::mouseClick(
        window_, Qt::LeftButton, Qt::NoModifier,
        create->mapToScene(QPointF(create->width() / 2, create->height() / 2))
            .toPoint());
    QTRY_VERIFY_WITH_TIMEOUT(
        !service->busy() &&
            !service->plan().value("state").toString().isEmpty() &&
            service->plan().value("state") != "planning",
        15000);
    QVERIFY2(service->plan().value("state") == "ready",
             qPrintable(QString::fromUtf8(
                 QJsonDocument(QJsonObject::fromVariantMap(service->plan()))
                     .toJson())));
    const auto target = output + "/唯一图片-converted.png";
    QVERIFY(!QFile::exists(target));
    const auto planId = service->plan()["id"].toString();
    QVERIFY(!planId.isEmpty());
    save("conversion-preflight-zh-CN");
    auto *back = find("returnToPreview");
    QVERIFY(back);
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      back->mapToScene(back->boundingRect().center()).toPoint());
    QTRY_VERIFY(!item("conversionWorkspace") && open->hasActiveFocus());
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      open->mapToScene(open->boundingRect().center()).toPoint());
    QTRY_VERIFY(find("submitImagePlan"));
    QCOMPARE(service->plan()["id"].toString(), planId);
    if (auto *ack = find("acknowledgeImageLosses"))
      QTest::mouseClick(
          window_, Qt::LeftButton, Qt::NoModifier,
          ack->mapToScene(QPointF(12, ack->height() / 2)).toPoint());
    auto *submit = find("submitImagePlan");
    QVERIFY(submit);
    QVERIFY(submit->isEnabled());
    QTest::mouseClick(
        window_, Qt::LeftButton, Qt::NoModifier,
        submit->mapToScene(QPointF(submit->width() / 2, submit->height() / 2))
            .toPoint());
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
                                 service->job().value("state") == "succeeded",
                             15000);
    QVERIFY(QFile::exists(target));
    const auto decoded = QImage(target);
    QCOMPARE(decoded.size(), QSize(64, 64));
    QCOMPARE(decoded.pixelColor(0, 0), QColor(Qt::cyan));
    const auto jobId = service->job()["id"].toString();
    const auto losses = service->plan()["items"]
                            .toList()[0]
                            .toMap()["preflight"]
                            .toMap()["losses"]
                            .toList();
    service->submit(!losses.isEmpty());
    QTRY_VERIFY(!service->busy());
    QVERIFY2(service->error().isEmpty(), qPrintable(service->error()));
    QCOMPARE(service->job()["id"].toString(), jobId);
    for (const auto &language :
         {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language);
      QTest::qWait(60);
      save("conversion-job-" + language);
    }
    desktop_->setLanguage("zh-CN");
    auto *acknowledgement =
        window_->findChild<QQuickItem *>("acknowledgeImageLosses");
    QVERIFY(acknowledgement);
    acknowledgement->setProperty("checked", true);
    service->invalidatePlan();
    QTRY_VERIFY(!acknowledgement->property("checked").toBool());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!find("conversionWorkspace"));
    QVERIFY(open);
    QCOMPARE(item("workspaceTab-conversion"), open.data());
    QTRY_VERIFY(open->hasActiveFocus());
    // A changed setting invalidates approval before any new submission.
    service->invalidatePlan();
    QVERIFY(service->plan().isEmpty());
    const auto oldJobs = service->jobs().size();
    service->submit(true);
    QCOMPARE(service->jobs().size(), oldJobs);
    const auto scope = QVariantMap{{"input_roots", QStringList{small_}},
                                   {"output_roots", QStringList{output}},
                                   {"allow_overwrite", false}};
    const auto options = QVariantMap{{"target", "png"}};
    service->preflight({source}, scope, options, "{name}-converted.{ext}",
                       "skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy(), 15000);
    QVERIFY2(service->error().isEmpty(), qPrintable(service->error()));
    QTRY_VERIFY_WITH_TIMEOUT(service->plan().value("state") != "planning",
                             15000);
    QVERIFY2(service->plan().value("state") == "ready",
             qPrintable(QString::fromUtf8(
                 QJsonDocument(QJsonObject::fromVariantMap(service->plan()))
                     .toJson())));
    service->submit(true);
    QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() &&
                                 service->job().value("plan_id") == service->plan().value("id") &&
                                 service->job().value("state") == "succeeded",
                             qPrintable(service->error()), 15000);
    QCOMPARE(service->job()["items"].toList()[0].toMap()["status"].toString(),
             QString("skipped"));
    service->preflight({source}, scope, options, "../escape.{ext}", "skip");
    QTRY_VERIFY(!service->busy());
    QVERIFY(!service->error().isEmpty());
    QVERIFY(service->plan().isEmpty());
    service->preflight({source}, scope, options, "cancelled.{ext}", "skip");
    service->cancelPreparation();
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy(), 15000);
    QVERIFY(!QFile::exists(output + "/cancelled.png"));
    const auto python = requireFixture("FORMAVIEW_TEST_MCP_PYTHON");
    const auto adapter = requireFixture("FORMAVIEW_TEST_MCP_ADAPTER");
    const auto client = requireFixture("FORMAVIEW_TEST_MCP_CLIENT");
    QVERIFY2(QFile::exists(python) && QFile::exists(adapter) &&
                 QFile::exists(client),
             "Explicit MCP verification runtime and client paths required");
    QVERIFY(!service->mcpEnabled());
    service->setMcpEnabled(true);
    const auto disableEndpoint = qScopeGuard([&] { service->setMcpEnabled(false); });
    QVERIFY(service->mcpEnabled());
    QVERIFY(service->lastClient().isEmpty());
    // The host is idle before the external client starts. Its task list must
    // still observe new MCP jobs without a user selection forcing poll().
    QTest::qWait(250);
    const auto configuration = QJsonDocument::fromJson(
        service->mcpConfiguration(python, adapter).toUtf8());
    QCOMPARE(configuration.object()["mcpServers"]
                 .toObject()["formaview-images"]
                 .toObject()["command"]
                 .toString(),
             python);
    QProcess process;
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *args) {
          args->flags |= CREATE_NO_WINDOW;
        });
#endif
    const auto report = root_ + "/gui-mcp-report.json";
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(python,
                  {client, "--endpoint", service->endpoint(), "--adapter",
                   adapter, "--source", source, "--output",
                   output + "/from-mcp.png", "--existing-job",
                   service->job()["id"].toString(), "--report", report});
    QTRY_VERIFY_WITH_TIMEOUT(process.state() == QProcess::NotRunning, 20000);
    QVERIFY2(process.exitCode() == 0, process.readAll().constData());
    QFile result(report);
    QVERIFY(result.open(QIODevice::ReadOnly));
    const auto mcpResult = QJsonDocument::fromJson(result.readAll()).object();
    auto expectedCapabilities = QJsonObject::fromVariantMap(service->capabilities());
    expectedCapabilities["max_export_plan_items"] = formaview::imaging::max_endpoint_plan_items;
    QCOMPARE(mcpResult["capabilities"].toObject(), expectedCapabilities);
    QCOMPARE(service->lastClient()["name"].toString(),
             QString("FormaView GUI integration"));
    QCOMPARE(service->lastClient()["protocol"].toString(),
             mcpResult["protocol"].toString());
    const auto externalJobVisible = [&] {
      const auto jobs = service->jobs();
      return std::any_of(jobs.cbegin(), jobs.cend(), [&](const QVariant &row) {
        return row.toMap().value("id").toString() ==
               mcpResult["job_id"].toString();
      });
    };
    QTRY_VERIFY_WITH_TIMEOUT(externalJobVisible(), 3000);
    service->selectJob(mcpResult["job_id"].toString());
    QCOMPARE(service->job()["state"].toString(), QString("succeeded"));
    QCOMPARE(QImage(output + "/from-mcp.png").pixelColor(0, 0),
             QColor(Qt::cyan));
    service->setMcpEnabled(false);
    QVERIFY(!service->mcpEnabled());
    service->setMcpEnabled(true);
    QVERIFY(service->mcpEnabled());
    QTest::qWait(250);
    const auto pipeRequest = [&](QJsonObject request, QJsonObject &reply) {
      request["version"] = 1;
      QLocalSocket pipe;
      pipe.connectToServer(service->endpoint());
      QTRY_COMPARE(pipe.state(), QLocalSocket::ConnectedState);
      pipe.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
      QTRY_VERIFY_WITH_TIMEOUT(pipe.canReadLine(), 5000);
      reply = QJsonDocument::fromJson(pipe.readLine()).object();
      QVERIFY2(!reply.contains("error"), qPrintable(QString::fromUtf8(QJsonDocument(reply).toJson())));
    };
    QJsonObject externalPlan;
    QJsonArray externalChannels;
    for (const auto *channel : {"R", "G", "B", "A"})
      externalChannels.append(QJsonObject{{"source", channel}, {"destination", channel}});
    pipeRequest({{"operation","create_plan"},{"items",QJsonArray{QJsonObject{
        {"input",source},{"output",output + "/without-client-metadata.png"},{"conflict","skip"},
        {"options",QJsonObject{{"target","png"},{"channels",externalChannels},
                              {"source_alpha","straight"},{"alpha_channel","A"}}}}}}}, externalPlan);
    QVERIFY(externalPlan.contains("plan_id"));
    QJsonObject externalState;
    for (int attempt = 0; attempt < 100; ++attempt) {
      pipeRequest({{"operation","get_plan"},{"id",externalPlan["plan_id"]}}, externalState);
      if (externalState["state"] == "ready") break;
      QTest::qWait(20);
    }
    QCOMPARE(externalState["state"].toString(), QString("ready"));
    QJsonObject externalJob;
    pipeRequest({{"operation","submit"},{"plan_id",externalPlan["plan_id"]},
        {"approval_digest",externalState["approval_digest"]},
        {"idempotency_key","gui-no-client-metadata"},{"acknowledge_losses",true}}, externalJob);
    QVERIFY(externalJob.contains("job_id"));
    QTRY_VERIFY_WITH_TIMEOUT([&] {
      const auto rows = service->jobs();
      return std::any_of(rows.cbegin(), rows.cend(), [&](const QVariant &row) {
        const auto value = row.toMap();
        return value["id"] == externalJob["job_id"].toString() && value["state"] == "succeeded";
      });
    }(), 5000);
    QVERIFY(service->lastClient().isEmpty());
    QCOMPARE(QImage(output + "/without-client-metadata.png").pixelColor(0,0), QColor(Qt::cyan));
    service->setMcpEnabled(false);
    service->preflight({source, small_ + "/unreadable.png"}, scope,
                       {{"target", "png"}}, "read-error-{index}.{ext}", "skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
                                 service->plan().value("state") != "planning",
                             15000);
    QVERIFY2(service->error().isEmpty(), qPrintable(service->error()));
    QCOMPARE(service->plan()["items"].toList().size(), 2);
    QCOMPARE(service->plan()["items"].toList()[0].toMap()["status"].toString(),
             QString("ready"));
    QCOMPARE(service->plan()["items"].toList()[1].toMap()["status"].toString(),
             QString("failed"));
    const auto layered = small_ + "/actual-layers.exr";
    // This case also runs independently of imageStructuresAndLayers.
    formaview::ImageSubresource layerSource;
    layerSource.data_window = layerSource.display_window = {0, 0, 1, 1};
    for (const auto &[name, value] : std::array<std::pair<const char *, float>, 7>{{
        {"beauty.R", .125F}, {"beauty.G", .25F}, {"beauty.B", .5F}, {"beauty.A", .75F},
        {"utility.Z", 1.5F}, {"mono.Y", .25F}, {"mono.A", .5F}}}) {
      formaview::ImageChannel channel; channel.name = name; channel.samples.scalar = formaview::ScalarType::Float32;
      channel.samples.element_count = 1; channel.samples.bytes.resize(sizeof(value));
      std::memcpy(channel.samples.bytes.data(), &value, sizeof(value));
      layerSource.channels.push_back(std::move(channel));
    }
    const auto layerBytes = formaview::imaging::encode_professional(layerSource, {});
    QFile layerFile(layered); QVERIFY(layerFile.open(QIODevice::WriteOnly));
    QCOMPARE(layerFile.write(reinterpret_cast<const char *>(layerBytes.data()), static_cast<qint64>(layerBytes.size())),
             static_cast<qint64>(layerBytes.size()));
    layerFile.close();
    service->preflight({source, layered}, scope, {{"target", "png"}},
                       "mapped-{index}.{ext}", "skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
                                 service->plan().value("state") != "planning",
                             15000);
    QCOMPARE(service->inputInfo().size(), 2);
    QCOMPARE(service->inputInfo()[1].toMap()["channels"].toList().size(), 7);
    QCOMPARE(service->plan()["items"].toList()[1].toMap()["status"].toString(),
             QString("failed"));
    QVariantList channels;
    for (const auto *channel : {"R", "G", "B", "A"})
      channels.append(QVariantMap{{"source", QString("beauty.") + channel},
                                  {"destination", channel}});
    const QVariantList overrides{QVariantMap{},
                                 QVariantMap{{"channels", channels},
                                             {"output_scalar", "uint8"},
                                             {"quantization", "clamp_round"},
                                             {"non_finite", "reject"},
                                             {"source_alpha", "straight"},
                                             {"alpha_channel", "beauty.A"}}};
    service->preflight({source, layered}, scope, {{"target", "png"}},
                       "mapped-{index}.{ext}", "skip", overrides);
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
                                 service->plan().value("state") != "planning",
                             15000);
    QVERIFY2(service->plan().value("state") == "ready",
             qPrintable(QString::fromUtf8(
                 QJsonDocument::fromVariant(service->plan()).toJson())));
    service->submit(true);
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
                                 service->job().value("state") == "succeeded",
                             15000);
    QCOMPARE(QImage(output + "/mapped-1.png").pixelColor(0, 0),
             QColor(Qt::cyan));
    QCOMPARE(QImage(output + "/mapped-2.png").pixelColor(0, 0),
             QColor(32, 64, 128, 191));
    // Re-entering with a different selection starts a draft for that file.
    desktop_->navigate(output);
    QTRY_COMPARE(desktop_->directory(), output);
    const auto newSource = output + "/mapped-2.png";
    auto *files = static_cast<FileList *>(desktop_->files());
    QTRY_VERIFY(idle() && files->indexOf(newSource) >= 0);
    desktop_->select(files->indexOf(newSource));
    QTRY_COMPARE(desktop_->selectedImages(), QStringList{newSource});
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      open->mapToScene(open->boundingRect().center()).toPoint());
    QTRY_VERIFY(find("conversionOutputRoot"));
    QCOMPARE(service->sourcePaths(), QStringList{newSource});
    QVERIFY(service->plan().isEmpty());
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
#endif
  void imageGuiWriteMatrix() {
#ifdef FORMAVIEW_IMAGE_UI
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(service);
    const auto output = root_ + "/gui-write-matrix";
    QVERIFY(QDir().mkpath(output));
    const auto source = small_ + "/唯一图片.png";
    desktop_->navigate(small_);
    QTRY_VERIFY(desktop_->directory() == small_ && idle());
    const auto sourceIndex =
        static_cast<FileList *>(desktop_->files())->indexOf(source);
    QVERIFY(sourceIndex >= 0);
    desktop_->select(sourceIndex);
    const QStringList targets{"png",  "jpeg", "bmp", "tga", "tiff",
                              "webp", "dds",  "hdr", "exr"};
    QJsonArray results;
    for (int i = 0; i < targets.size(); ++i) {
      const auto target = targets[i];
      auto *open = item("workspaceTab-conversion");
      QVERIFY(open && open->isEnabled());
      QTest::mouseClick(
          window_, Qt::LeftButton, Qt::NoModifier,
          open->mapToScene({open->width() / 2, open->height() / 2}).toPoint());
      QTRY_VERIFY(item("conversionSteps"));
      item("conversionSteps")->setProperty("currentIndex", 0);
      QTRY_VERIFY(item("conversionTarget"));
      QPointer<QObject> dialog(
          window_->findChild<QObject *>("conversionWorkspace"));
      QVERIFY(dialog);
      const auto close = qScopeGuard([dialog] {
        if (dialog)
          QMetaObject::invokeMethod(dialog, "close");
      });
      item("conversionAdvancedSettings")->setProperty("checked", true);
      QTRY_VERIFY(!qobject_cast<ImageJobs *>(desktop_->imageJobs())->importing());
      QVERIFY(!qobject_cast<ImageJobs *>(desktop_->imageJobs())->sourceRoots().isEmpty());
      item("conversionOutputRoot")->setProperty("text", output);
      item("conversionTarget")->setProperty("currentIndex", i);
      auto *advanced = item("conversionAdvanced");
      QVERIFY(advanced);
      advanced->setProperty("checked", true);
      const bool floating = target == "hdr" || target == "exr";
      item("conversionDepth")->setProperty("currentIndex", floating ? 4 : 0);
      item("conversionAlphaAction")
          ->setProperty(
              "currentIndex",
              target == "jpeg" || target == "bmp" || target == "hdr" ? 1 : 0);
      item("conversionAllowLossy")
          ->setProperty("checked", target == "jpeg" || target == "hdr");
      item("conversionQuantize")->setProperty("checked", floating);
      auto *preflight = item("createImagePlan");
      QVERIFY(preflight && preflight->isEnabled());
      QTest::mouseClick(
          window_, Qt::LeftButton, Qt::NoModifier,
          preflight
              ->mapToScene({preflight->width() / 2, preflight->height() / 2})
              .toPoint());
      QTRY_VERIFY_WITH_TIMEOUT(
          !service->busy() && (!service->error().isEmpty() ||
                               (!service->plan().isEmpty() &&
                                service->plan().value("state") != "planning")),
          15000);
      QVERIFY2(service->error().isEmpty(),
               qPrintable(target + ": " + service->error()));
      QVERIFY2(service->plan().value("state") == "ready",
               qPrintable(QString::fromUtf8(
                   QJsonDocument::fromVariant(service->plan()).toJson())));
      const auto lossItems = service->plan()
                                 .value("items")
                                 .toList()[0]
                                 .toMap()
                                 .value("preflight")
                                 .toMap()
                                 .value("losses")
                                 .toList();
      auto *ack = window_->findChild<QQuickItem *>("acknowledgeImageLosses");
      QVERIFY(ack);
      if (!lossItems.isEmpty()) {
        QVERIFY(ack->isEnabled());
        ack->setProperty("checked", true);
      }
      auto *submit = item("submitImagePlan");
      QVERIFY(submit && submit->isEnabled());
      QTest::mouseClick(
          window_, Qt::LeftButton, Qt::NoModifier,
          submit->mapToScene({submit->width() / 2, submit->height() / 2})
              .toPoint());
      QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
                                   service->job().value("state") == "succeeded",
                               15000);
      const auto path = output + "/唯一图片-converted." + target;
      QVERIFY(QFile::exists(path));
      auto document = formaview::imaging::ImageDocument::open(
          std::filesystem::path(path.toStdWString()));
      auto decoded = document.decode(0);
      QCOMPARE(decoded.data_window.width, 64ULL);
      QCOMPARE(decoded.data_window.height, 64ULL);
      for (const auto &channel : decoded.channels)
        if (channel.name == "R" || channel.name == "G" || channel.name == "B")
          QVERIFY2(std::abs(formaview::imaging::interpreted_value(channel, 0) -
                            (channel.name == "R" ? 0. : 1.)) < .025,
                   qPrintable(target));
      results.append(QJsonObject{
          {"target", target},
          {"job", service->job().value("id").toString()},
          {"path", path},
          {"sha256", QString::fromStdString(
                         document.description().source.identity.sha256)}});
      QTest::keyClick(window_, Qt::Key_Escape);
      QTRY_VERIFY(!item("conversionTarget"));
    }
    evidence_["image_gui_write_targets"] = results;
#endif
  }
  void mcpSwitchReconnect() {
#ifdef FORMAVIEW_IMAGE_UI
    auto *jobs = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(jobs && !jobs->mcpEnabled());
    const auto config = QJsonDocument::fromJson(jobs->desktopMcpConfiguration().toUtf8())
                            .object()["mcpServers"].toObject()["formaview-images"].toObject();
    const auto args = config["args"].toArray().toVariantList();
    QCOMPARE(args.size(), 2);
    const auto command = config["command"].toString();
    if (!QFileInfo::exists(command)) QSKIP("Build the packaged MCP adapter for this test");
    QTemporaryDir folders;
    QVERIFY(folders.isValid());
    const QString output = folders.filePath("output");
    QVERIFY(QDir().mkpath(output));
    jobs->startDesktopMcp(folders.filePath("missing"), output, false);
    QVERIFY(!jobs->mcpEnabled() && !jobs->mcpStarting() && !jobs->error().isEmpty());
    jobs->dismissError();
    auto *dialog = window_->findChild<QObject *>("mcpSettingsDialog");
    desktop_->preference("mcpInputRoot", small_);
    desktop_->preference("mcpOutputRoot", output);
    QVERIFY(QMetaObject::invokeMethod(dialog, "open", Q_ARG(QVariant, "permissions")));
    const auto cleanup = qScopeGuard([&] {
      if (jobs->mcpEnabled()) jobs->setMcpEnabled(false);
      QMetaObject::invokeMethod(dialog, "close");
    });
    QTRY_VERIFY(item("mcpEnableButton"));
    auto *toggle = item("mcpEnableButton");
    auto *modal = window_->findChild<QObject *>("settingsModal");
    QTRY_VERIFY(modal && modal->property("opened").toBool());
    QTRY_VERIFY(toggle->isEnabled() && toggle->width() > 0 && toggle->height() > 0);
    save("mcp-single-switch");
    const auto click = [&] {
      QSignalSpy clicked(toggle, SIGNAL(clicked()));
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        toggle->mapToScene(toggle->boundingRect().center()).toPoint());
      QCOMPARE(clicked.count(), 1);
    };
    click();
    QTRY_VERIFY2_WITH_TIMEOUT(jobs->mcpEnabled(), qPrintable(jobs->error()), 10000);
    const auto first = jobs->endpoint();
    QProcess client;
    client.start(command, {args[0].toString(), args[1].toString()});
    QVERIFY(client.waitForStarted());
    const auto send = [&](const QByteArray &message) { client.write(message + '\n'); };
    send(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"switch-test","version":"1"}}})");
    QTRY_VERIFY2_WITH_TIMEOUT(client.canReadLine(), client.readAllStandardError().constData(), 30000);
    QVERIFY(QJsonDocument::fromJson(client.readLine()).object()["result"].toObject().contains("serverInfo"));
    send(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    const auto call = [&](int id) {
      send(R"({"jsonrpc":"2.0","method":"tools/call","params":{"name":"get_image_capabilities","arguments":{}},"id":)" + QByteArray::number(id) + "}");
    };
    const auto verifyReply = [&](int id, bool error) {
      QTRY_VERIFY_WITH_TIMEOUT(client.canReadLine(), 10000);
      const auto reply = QJsonDocument::fromJson(client.readLine()).object();
      QCOMPARE(reply["id"].toInt(), id);
      QVERIFY(reply["result"].isObject());
      QCOMPARE(reply["result"].toObject()["isError"].toBool(), error);
    };
    call(2); verifyReply(2, false);
    QTRY_COMPARE(jobs->lastClient().value("name").toString(), QString("switch-test"));
    click();
    QTRY_VERIFY(!jobs->mcpEnabled());
    QVERIFY(!QFileInfo::exists(args[1].toString()));
    call(3); verifyReply(3, true);
    click();
    QTRY_VERIFY(jobs->mcpEnabled());
    QVERIFY(jobs->endpoint() != first);
    call(4); verifyReply(4, false);
    client.closeWriteChannel();
    QTRY_COMPARE_WITH_TIMEOUT(client.state(), QProcess::NotRunning, 15000);
    QCOMPARE(client.exitCode(), 0);
    const auto diagnostics = client.readAllStandardError();
    QVERIFY2(!diagnostics.contains("Traceback"), diagnostics.constData());
#endif
  }
  void mcpSettingsInteraction() {
    try {
#ifdef FORMAVIEW_IMAGE_UI
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(service && !service->mcpEnabled());
    const auto output = root_ + "/mcp-settings-output";
    QVERIFY(QDir().mkpath(output));
    const auto python = requireFixture("FORMAVIEW_TEST_MCP_PYTHON");
    const auto adapter = requireFixture("FORMAVIEW_TEST_MCP_ADAPTER");
    desktop_->preference("mcpInputRoot", small_);
    desktop_->preference("mcpOutputRoot", output);
    auto *dialog = window_->findChild<QObject *>("mcpSettingsDialog");
    QVERIFY(dialog);
    QVERIFY(QMetaObject::invokeMethod(dialog, "open", Q_ARG(QVariant, "permissions")));
    const auto closeSettings = qScopeGuard([popup = QPointer<QObject>(dialog)] {
      if (popup)
        QMetaObject::invokeMethod(popup, "close");
    });
    QTRY_VERIFY(item("mcpEnableButton"));
    auto *modal = dialog->findChild<QObject *>("settingsModal");
    QTRY_VERIFY(modal && modal->property("opened").toBool());
    auto *input = item("mcpInput");
    QVERIFY(input);
    QTRY_VERIFY(window_->isActive());
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      input->mapToScene(input->boundingRect().center()).toPoint());
    QTRY_VERIFY(input->hasActiveFocus());
    QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
    QTRY_COMPARE(input->property("selectedText"), input->property("text"));
    QInputMethodEvent commit;
    commit.setCommitString(small_);
    QCoreApplication::sendEvent(input, &commit);
    QCOMPARE(input->property("text").toString(), small_);
    auto *enable = item("mcpEnableButton");
    QVERIFY(enable && enable->isEnabled());
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
        enable->mapToScene(enable->boundingRect().center()).toPoint());
    QTRY_VERIFY2(service->mcpEnabled(), qPrintable(service->error()));
    QVERIFY(!input->isEnabled());
    // Applying MCP permissions switches the backend's authorization scope.
    // Seed an approved GUI job in that scope, not an archived job from the
    // broader local-export scope used by the preceding matrix test.
    const auto configuredScope = service->scope();
    auto scopedInputs = configuredScope;
    scopedInputs.remove("policy_revision");
    const auto previousScopedJob = service->job().value("id").toString();
    service->preflight({small_ + "/唯一图片.png"}, scopedInputs,
                       {{"target", "png"}}, "settings-existing.{ext}", "skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", 15000);
    service->submit(true);
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
        service->job().value("id").toString() != previousScopedJob &&
        service->job().value("state") == "succeeded", 15000);
    QCOMPARE(service->scope(), configuredScope);
    QVERIFY(service->lastClient().isEmpty());
    QProcess process;
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *args) {
          args->flags |= CREATE_NO_WINDOW;
        });
#endif
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(python, {requireFixture("FORMAVIEW_TEST_MCP_CLIENT"),
                           "--endpoint", service->endpoint(), "--adapter",
                           adapter, "--source", small_ + "/唯一图片.png",
                           "--output", output + "/settings-client.png",
                           "--existing-job", service->job()["id"].toString(),
                           "--report", root_ + "/settings-mcp-report.json"});
    QTRY_VERIFY_WITH_TIMEOUT(process.state() == QProcess::NotRunning, 20000);
    QVERIFY2(process.exitCode() == 0, process.readAll().constData());
    QTRY_VERIFY(!service->lastClient().isEmpty());
    auto *scroll = item("mcpSettingsScroll");
    QVERIFY(scroll);
    auto *flickable =
        qvariant_cast<QQuickItem *>(scroll->property("contentItem"));
    QVERIFY(flickable);
    for (const auto &language :
         {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language);
      flickable->setProperty("contentY", 0);
      QTest::qWait(60);
      save("mcp-enabled-" + language);
    }
    desktop_->setLanguage("zh-CN");
    flickable->setProperty(
        "contentY",
        0.);
    QTest::qWait(60);
    auto *copyCommand = item("mcpCopyCommand");
    QVERIFY(copyCommand && copyCommand->isEnabled());
    QGuiApplication::clipboard()->clear();
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                      copyCommand->mapToScene(copyCommand->boundingRect().center()).toPoint());
    QTRY_COMPARE(QGuiApplication::clipboard()->text(), service->mcpCommand());
    auto *copy = item("mcpCopyConfig");
    QVERIFY(copy && copy->isEnabled());
    QGuiApplication::clipboard()->clear();
    QTest::mouseClick(
        window_, Qt::LeftButton, Qt::NoModifier,
        copy->mapToScene({copy->width() / 2, copy->height() / 2}).toPoint());
    QTRY_VERIFY(!QGuiApplication::clipboard()->text().isEmpty());
    const auto config =
        QJsonDocument::fromJson(QGuiApplication::clipboard()->text().toUtf8())
            .object()["mcpServers"]
            .toObject()["formaview-images"]
            .toObject();
    QCOMPARE(config["command"].toString(), service->mcpCommand());
    QVERIFY(QFileInfo(config["command"].toString()).isFile());
    QCOMPARE(config["args"].toArray().first().toString(), QString("--connect"));
    save("mcp-copy-config");
    flickable->setProperty("contentY", 0);
    QTest::qWait(60);
    QTest::mouseClick(
        window_, Qt::LeftButton, Qt::NoModifier,
        enable->mapToScene({enable->width() / 2, enable->height() / 2})
            .toPoint());
    QTRY_VERIFY(!service->mcpEnabled());
    QVERIFY(copy->isEnabled());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!dialog->property("visible").toBool());
#endif
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void textureSettingsAndHelp() {
#ifdef FORMAVIEW_IMAGE_UI
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(service);
    const auto originalSize = window_->size();
    const auto preferences = desktop_->preferences();
    QString originalTemplate;
    int originalPreset = -1;
    const auto cleanup = qScopeGuard([&] {
      if (originalPreset >= 0) {
        if (auto *field = window_->findChild<QObject *>("conversionNamingTemplate")) field->setProperty("text", originalTemplate);
        if (auto *preset = window_->findChild<QObject *>("conversionNamingPreset")) preset->setProperty("currentIndex", originalPreset);
      }
      if (auto *w = window_->findChild<QObject *>("conversionWorkspace")) QMetaObject::invokeMethod(w, "close");
      desktop_->preference("density", preferences.value("density"));
      desktop_->setLanguage("zh-CN"); window_->resize(originalSize);
    });
    QVERIFY(QMetaObject::invokeMethod(item("workspace"), "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "")));
    auto *workspace = window_->findChild<QObject *>("conversionWorkspace"); QVERIFY(workspace);
    workspace->setProperty("modelMode", false);
    originalTemplate = item("conversionNamingTemplate")->property("text").toString();
    originalPreset = item("conversionNamingPreset")->property("currentIndex").toInt();
    service->setSourceInputs({small_ + "/唯一图片.png"});
    QTRY_VERIFY(!service->importing());
    const auto click = [&](const char *name) {
      window_->requestActivate(); QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
      auto *control = item(name); QVERIFY(control && control->isEnabled());
      control->forceActiveFocus(); QTest::qWait(100);
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, control->mapToScene({control->width()/2, control->height()/2}).toPoint());
    };
    auto *target = item("conversionTarget"); QVERIFY(target);
    const auto targets = service->capabilities()["write_targets"].toList();
    target->setProperty("currentIndex", targets.indexOf("png"));
    QTRY_VERIFY(item("pngCompressionExplanation") && item("pngCompressionExplanation")->isVisible());
    QVERIFY(item("pngCompressionExplanation")->property("text").toString().contains("0"));
    click("conversionNamingHelp");
    QPointer<QQuickWindow> help;
    QTRY_VERIFY([&] { for (auto *w : QGuiApplication::allWindows()) if (w->objectName() == "conversionNamingWindow") help = qobject_cast<QQuickWindow *>(w); return help && help->isExposed(); }());
    QCOMPARE(help->modality(), Qt::NonModal); QCOMPARE(help->transientParent(), window_);
    QVERIFY(help->flags().testFlag(Qt::ExpandedClientAreaHint));
#ifdef Q_OS_WIN
    QVERIFY(help->findChild<QObject *>("nativeWindowChrome"));
    const auto helpHandle = reinterpret_cast<HWND>(help->winId());
    POINT p{qRound(70 * help->devicePixelRatio()), qRound(26 * help->devicePixelRatio())};
    QVERIFY(ClientToScreen(helpHandle, &p));
    QCOMPARE(SendMessageW(helpHandle, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)), LRESULT(HTCAPTION));
#endif
    click("conversionNamingHelp");
    int helpCount = 0;
    for (auto *w : QGuiApplication::allWindows()) if (w->objectName() == "conversionNamingWindow") ++helpCount;
    QCOMPARE(helpCount, 1);
    window_->requestActivate(); QTRY_VERIFY(window_->isActive());
    auto *pattern = item("conversionNamingTemplate"); QVERIFY(pattern); pattern->forceActiveFocus();
    QVERIFY(QMetaObject::invokeMethod(pattern, "selectAll"));
    QInputMethodEvent edit; edit.setCommitString("{index}-{name}.{ext}"); QCoreApplication::sendEvent(pattern, &edit);
    QCOMPARE(pattern->property("text").toString(), QString("{index}-{name}.{ext}"));
    QVERIFY(help->isVisible());
    window_->resize(1280, 800);
    for (const auto &density : {QString("standard"), QString("compact")}) {
      desktop_->preference("density", density);
      help->resize(density == "compact" ? QSize(440, 340) : QSize(580, 480));
      for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
        desktop_->setLanguage(language); QTest::qWait(100);
        const auto png = "texture-settings-" + density + '-' + language;
        save(png);
        QVERIFY(captureWindow(help).save(root_ + '/' + png + "-help.png"));
        for (const auto *name : {"addConversionImages", "addConversionFolder"}) {
          auto *button = item(name); QVERIFY(button && button->isVisible());
          const auto box = button->mapRectToScene(button->boundingRect());
          QVERIFY2(box.right() <= window_->width() && box.left() >= 0, name);
        }
      }
    }
    help->requestActivate(); QTRY_VERIFY(help->isActive());
    QTest::keyClick(help, Qt::Key_Escape); QTRY_VERIFY(!help);
    QCOMPARE(pattern->property("text").toString(), QString("{index}-{name}.{ext}"));
    click("conversionNamingHelp");
    QTRY_VERIFY([&] { for (auto *w : QGuiApplication::allWindows()) if (w->objectName() == "conversionNamingWindow") help = qobject_cast<QQuickWindow *>(w); return !help.isNull(); }());
    QVERIFY(QMetaObject::invokeMethod(workspace, "close")); QTRY_VERIFY(!help);
    QObject *about = nullptr;
    for (auto *object : window_->findChildren<QObject *>())
      if (object->property("title").toString() == "FormaView" && object->property("modal").isValid()) about = object;
    QVERIFY(about && about->property("modal").toBool());
    for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language);
      QVERIFY(QMetaObject::invokeMethod(about, "open")); QTRY_VERIFY(about->property("opened").toBool());
      save("about-theme-" + language);
      window_->requestActivate(); QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
      QTest::keyClick(window_, Qt::Key_Escape); QTRY_VERIFY(!about->property("visible").toBool());
    }
#endif
  }
  void imageJournalPathValidation() {
#ifdef FORMAVIEW_IMAGE_UI
    const auto previousRoot = qgetenv("FORMAVIEW_IMAGE_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
      qputenv("FORMAVIEW_IMAGE_STATE_ROOT", previousRoot);
    });
    const auto localRoot = root_ + "/journal-path-validation";
    QVERIFY(QDir().mkpath(localRoot + "/input"));
    QVERIFY(QDir().mkpath(localRoot + "/output"));
    const QVariantMap scope{{"input_roots", QStringList{localRoot + "/input"}},
                            {"output_roots", QStringList{localRoot + "/output"}},
                            {"allow_overwrite", false}};
    const QStringList rejectedRoots{
        QStringLiteral("\\\\localhost\\formaview-no-such-share\\journal"),
        QStringLiteral("//localhost/formaview-no-such-share/journal"),
        QStringLiteral("\\\\?\\UNC\\localhost\\formaview-no-such-share\\journal"),
        localRoot + "/must-not-create/../escaped"};
    for (const auto &stateRoot : rejectedRoots) {
      qputenv("FORMAVIEW_IMAGE_STATE_ROOT", stateRoot.toUtf8());
      ImageJobs jobs;
      jobs.configureScope(scope);
      QTRY_VERIFY_WITH_TIMEOUT(!jobs.busy(), 10000);
      QVERIFY2(jobs.error().startsWith("out_of_scope: "), qPrintable(jobs.error()));
      QVERIFY(!jobs.configured());
      QVERIFY(jobs.plan().isEmpty());
    }
    QVERIFY(!QDir(localRoot + "/must-not-create").exists());
    QVERIFY(!QDir(localRoot + "/escaped").exists());
    qputenv("FORMAVIEW_IMAGE_STATE_ROOT", (localRoot + "/valid-state").toUtf8());
    ImageJobs valid;
    valid.configureScope(scope);
    QTRY_VERIFY_WITH_TIMEOUT(!valid.busy(), 10000);
    QVERIFY2(valid.error().isEmpty(), qPrintable(valid.error()));
    QVERIFY(valid.configured());
    QCOMPARE(QDir(localRoot + "/valid-state").entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 2);
#endif
  }
  void imageDirectorySelection() {
#ifdef FORMAVIEW_IMAGE_UI
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(service && !service->mcpEnabled());
    const auto directory = small_ + "/discovery";
    QVERIFY(QDir().mkpath(directory + "/nested"));
    for (int i = 0; i < 129; ++i)
      QVERIFY(QFile::copy(small_ + "/唯一图片.png", directory + QString("/image-%1.png").arg(i, 3, 10, QLatin1Char('0'))));
    QVERIFY(QFile::copy(small_ + "/唯一图片.png", directory + "/nested/inside.png"));
#ifdef Q_OS_WIN
    const auto ambiguousPath = L"\\\\?\\" + QDir::toNativeSeparators(directory + "/trailing.png.").toStdWString();
    const auto ambiguous = CreateFileW(ambiguousPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    QVERIFY(ambiguous != INVALID_HANDLE_VALUE); CloseHandle(ambiguous);
    // Qt's normal Win32 path cleanup strips the trailing dot. Remove exactly
    // the extended-path fixture we created, including on assertion failure.
    const auto removeAmbiguous = qScopeGuard([&] { QVERIFY(DeleteFileW(ambiguousPath.c_str())); });
#endif
    QVERIFY(QMetaObject::invokeMethod(item("workspace"), "openConversion", Q_ARG(QVariant, 0), Q_ARG(QVariant, "")));
    const auto closeConversion = qScopeGuard([&] {
      if (auto *w = window_->findChild<QObject *>("conversionWorkspace")) QMetaObject::invokeMethod(w, "close");
      service->clearSources();
    });
    QTRY_VERIFY(item("addConversionImages") && item("addConversionImages")->isVisible());
    QVERIFY(item("addConversionFolder")->isVisible());
    QVERIFY(!item("conversionIncludeSubfolders")->property("checked").toBool());
    auto *dialog = window_->findChild<QObject *>("conversionImageFileDialog");
    QVERIFY(dialog); QCOMPARE(dialog->property("fileMode").toInt(), 1);
    service->clearSources();
    // No output directory or configured image service is needed to import.
    service->addSourceFolder(directory, false);
    QTRY_VERIFY_WITH_TIMEOUT(!service->importing(), 10000);
    QCOMPARE(service->sourcePaths().size(), 129);
    QCOMPARE(service->sourceRoots().size(), 1);
    QCOMPARE(service->importResult()["added"].toInt(), 129);
#ifdef Q_OS_WIN
    QCOMPARE(service->importResult()["rejected"].toInt(), 1);
#endif
    service->addSourceFiles({directory + "/image-000.png", directory + "/image-001.png"});
    QTRY_VERIFY_WITH_TIMEOUT(!service->importing(), 10000);
    QCOMPARE(service->sourcePaths().size(), 129);
    QCOMPARE(service->importResult()["duplicates"].toInt(), 2);
    service->addSourceFolder(directory, true);
    QTRY_VERIFY_WITH_TIMEOUT(!service->importing(), 10000);
    QCOMPARE(service->sourcePaths().size(), 130);
    QCOMPARE(service->sourceRoots().size(), 1);
    service->addSourceFiles({small_ + "/唯一图片.png"});
    QTRY_VERIFY_WITH_TIMEOUT(!service->importing(), 10000);
    QCOMPARE(service->sourcePaths().size(), 131);
    QCOMPARE(service->sourceRoots().size(), 1);
    const auto baseline = service->sourcePaths();
    service->addSourceFolder(directory, true); service->cancelImport();
    QTest::qWait(100); QCOMPARE(service->sourcePaths(), baseline);
    service->addSourceFolder(directory + "/missing", false);
    QTRY_VERIFY_WITH_TIMEOUT(!service->importing(), 10000);
    QVERIFY(service->importResult().contains("error")); QCOMPARE(service->sourcePaths(), baseline);
    QVERIFY(QDir().mkpath(directory + "/empty"));
    service->addSourceFolder(directory + "/empty", false);
    QTRY_VERIFY_WITH_TIMEOUT(!service->importing(), 10000);
    QVERIFY(service->importResult()["empty"].toBool()); QCOMPARE(service->sourcePaths(), baseline);
    service->removeSource(small_ + "/唯一图片.png");
    QCOMPARE(service->sourcePaths().size(), 130);
    service->removeSource(directory + "/nested/inside.png");
    QCOMPARE(service->sourcePaths().size(), 129);
    const auto output = root_ + "/discovery-output"; QVERIFY(QDir().mkpath(output));
    item("conversionOutputRoot")->setProperty("text", output);
    service->preflight(service->sourcePaths(), {{"input_roots", service->sourceRoots()}, {"output_roots", QStringList{output}}}, {{"target", "tga"}}, "{index}-{name}.{ext}", "skip");
    QTRY_VERIFY_WITH_TIMEOUT(service->plan()["state"] == "ready", reviewPreflightWaitMs);
    QCOMPARE(service->plan()["total"].toInt(), 129);
    QCOMPARE(service->plan()["batch_count"].toInt(), 3);
    QVERIFY(QDir(output).entryList(QDir::Files).isEmpty());
    service->submit(true);
    QTRY_VERIFY_WITH_TIMEOUT(service->job()["state"] == "succeeded", reviewPreflightWaitMs);
    QCOMPARE(service->job()["items"].toList().size(), 129);
    item("conversionSteps")->setProperty("currentIndex", 2);
    QTRY_VERIFY(item("imageGroupProgress"));
    QVERIFY(item("imageGroupProgress")->property("text").toString().contains("129 / 129"));
    QVERIFY(QFileInfo::exists(output + "/129-image-128.tga"));
    for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language); QTest::qWait(60);
      save("conversion-import-" + language);
    }
    desktop_->setLanguage("zh-CN");
    service->clearSources();
    QStringList boundary;
    for (int i = 0; i < 4096; ++i) boundary.append(directory + QString("/limit-%1.png").arg(i));
    service->addSourceFiles(boundary); QTRY_VERIFY(!service->importing());
    QCOMPARE(service->sourcePaths().size(), 4096);
    service->addSourceFiles({directory + "/limit-extra.png"}); QTRY_VERIFY(!service->importing());
    QCOMPARE(service->sourcePaths().size(), 4097); QVERIFY(!service->importResult().contains("error"));
    service->clearSources();
    QStringList roots;
    for (int i = 0; i < 64; ++i) roots.append(directory + QString("/root-%1/image.png").arg(i));
    service->addSourceFiles(roots); QTRY_VERIFY(!service->importing());
    QCOMPARE(service->sourceRoots().size(), 64);
    service->addSourceFiles({directory + "/root-extra/image.png"}); QTRY_VERIFY(!service->importing());
    QCOMPARE(service->sourcePaths().size(), 65); QCOMPARE(service->sourceRoots().size(), 65);
    QVERIFY(!service->importResult().contains("error"));
#endif
  }
  void approvedPageReviewCleanup() {
#ifdef FORMAVIEW_IMAGE_UI
    auto *workspace = item("workspace");
    auto *settings = window_->findChild<QObject *>("mcpSettingsDialog");
    auto *unsaved = window_->findChild<QObject *>("unsavedSettingsDialog");
    QVERIFY(workspace && settings && unsaved && desktop_->imageJobs());
    desktop_->setLanguage("zh-CN");
    const auto preferences = desktop_->preferences();
    const auto rescue = qScopeGuard([&] {
      QMetaObject::invokeMethod(unsaved, "close");
      settings->setProperty("afterLeave", QVariant::fromValue(QJSValue(QJSValue::NullValue)));
      workspace->setProperty("settingsVisible", false);
      workspace->setProperty("focusMode", false);
    });
    for (const bool modalAlreadyOpen : {false, true}) {
      QVERIFY(QMetaObject::invokeMethod(settings, "open", Q_ARG(QVariant, "general")));
      QTRY_VERIFY(settings->property("visible").toBool() && !settings->property("dirty").toBool());
      const auto density = desktop_->preferences().value("density").toString();
      auto *choice = item(density == "compact" ? "settingsDensityStandard" : "settingsDensityCompact");
      QVERIFY(choice && QMetaObject::invokeMethod(choice, "clicked"));
      QVERIFY(settings->property("dirty").toBool());
      if (modalAlreadyOpen) {
        // This also leaves a pending window-close callback, which cleanup
        // must cancel rather than execute while discarding the draft.
        QVERIFY(!window_->close());
        QTRY_VERIFY(unsaved->property("opened").toBool());
      }
      workspace->setProperty("settingsVisible", false);
      QVERIFY(settings->property("dirty").toBool());
      const auto leaveEarly = [&] {
        const auto cleanup = qScopeGuard([&] { restorePageReviewUi(); });
        return; // Same scope unwinding as a QTest assertion before MCP setup.
      };
      leaveEarly();
      QTRY_VERIFY(!unsaved->property("visible").toBool());
      QVERIFY(!settings->property("dirty").toBool());
      QVERIFY(!settings->property("visible").toBool());
      QVERIFY(window_->isVisible());
      QTRY_VERIFY(window_->isExposed());
      QCOMPARE(desktop_->preferences(), preferences);
      auto *focus = item("globalFocusPreview");
      QVERIFY(focus && focus->isVisible());
      QTest::qWait(100); // Allow the restored page's layout to polish before input.
      QSignalSpy clicked(focus, SIGNAL(clicked()));
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
          focus->mapToScene({focus->width()/2, focus->height()/2}).toPoint());
      QCOMPARE(clicked.count(), 1);
      QVERIFY(workspace->property("focusMode").toBool());
      QVERIFY(QMetaObject::invokeMethod(focus, "clicked"));
      QVERIFY(!workspace->property("focusMode").toBool());
    }
#else
    QSKIP("Image UI is not compiled into this build");
#endif
  }
  void approvedPageReview() {
#ifdef FORMAVIEW_IMAGE_UI
    auto *workspace = item("workspace");
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(workspace && session && service);
    // QTest assertions return early. Leave the shared window in the same
    // normal-preview state on failure as on successful completion.
    const auto restoreReviewUi = qScopeGuard([&] { restorePageReviewUi(); });
    QJsonObject validationWaits{{"cancel_preflight_budget_ms", reviewPreflightWaitMs},
      {"producer_preflight_budget_ms", reviewProducerPreflightWaitMs},
      {"producer_signal_budget_ms", reviewProducerSignalWaitMs}};
    const auto recordWaits = qScopeGuard([&] { evidence_["review_validation_waits"] = validationWaits; });
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("focusMode", false);
    const auto captureMatrix = [&](const QString &page) {
      const auto previousSize = window_->size();
      const auto previousLanguage = desktop_->language();
      for (const auto &size : {QSize(1600,900), QSize(1280,800)}) {
        window_->resize(size);
        for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
          desktop_->setLanguage(language);
          QTest::qWait(80);
          const auto name = "review-" + page + "-" + QString::number(size.width()) + "-" + language;
          QVERIFY(captureWindow(window_).save(root_ + "/" + name + ".png"));
        }
      }
      window_->resize(previousSize);
      desktop_->setLanguage(previousLanguage);
      QTest::qWait(80);
    };
    const QList<QPair<QString, QString>> samples{
      {"rgba", small_ + "/唯一图片.png"},
      {"tile", small_ + "/two-channel.dds"},
      {"exr", small_ + "/显示精度.exr"},
      {"dds", root_ + "/fixtures/image/subresources-0.dds"},
      {"part", root_ + "/fixtures/image/multipart.exr"},
      {"layers", small_ + "/actual-layers.exr"}};
    QJsonArray sources;
    for (const auto &[page, path] : samples) {
      QVERIFY2(QFile::exists(path), qPrintable(path));
      desktop_->openPath(path);
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->available() && session->path() == path, 15000);
      QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
      session->setting("tiled", page == "tile");
      if (page == "exr") {
        session->setting("colour", true);
        session->setting("exposure", 1.);
        session->setting("srgb", true);
        session->sample(-3,7);
      }
      if (page == "dds") {
        session->selectDimension("array", 1); QTRY_VERIFY(!session->busy());
        session->selectDimension("face", 5); QTRY_VERIFY(!session->busy());
        session->selectDimension("mip", 2); QTRY_VERIFY(!session->busy());
      }
      if (page == "part") { session->selectSubresource(1); QTRY_VERIFY(!session->busy()); }
      item("pixelToggle")->setProperty("checked", page == "exr" || page == "tile");
      if (auto *section = item("imageChannelSection")) section->setProperty("checked", page == "layers");
      if (auto *section = item("imageMetadataSection")) section->setProperty("checked", page == "part");
      sources.append(QJsonObject{{"page", page}, {"path",path}, {"sha256", session->info()["sha256"].toString()}, {"selected",session->selected()}, {"info",QJsonObject::fromVariantMap(session->info())}});
      captureMatrix(page);
    }
    desktop_->openPath(small_ + "/review-missing.exr");
    QTRY_VERIFY(!desktop_->busy() && !desktop_->error().isEmpty());
    captureMatrix("failed-retained");
    desktop_->dismissError();
    desktop_->clearAsset();
    captureMatrix("empty");
    const QString reviewInput = root_ + "/page-review-input";
    const QString reviewOutput = root_ + "/page-review-output";
    QVERIFY(QDir().mkpath(reviewInput) && QDir().mkpath(reviewOutput));
    service->configureScope({{"input_roots", QStringList{reviewInput}},
                             {"output_roots", QStringList{reviewOutput}},
                             {"allow_overwrite", false}});
    QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->error().isEmpty(),
                              qPrintable(service->error()), 15000);
    auto *settings = window_->findChild<QObject *>("mcpSettingsDialog");
    QVERIFY(settings);
    QVERIFY(QMetaObject::invokeMethod(settings, "open", Q_ARG(QVariant, "permissions")));
    QTRY_VERIFY(item("mcpEnableButton"));
    captureMatrix("mcp-off");
    service->setMcpEnabled(true);
    QTRY_VERIFY(service->mcpEnabled());
    captureMatrix("mcp-endpoint");
    service->setMcpEnabled(false);
    QVERIFY(QMetaObject::invokeMethod(settings, "close"));
    // A real source change between preflight and execution produces partial success.
    auto reviewScope = service->scope();
    reviewScope.remove("policy_revision");
    const auto input = reviewScope.value("input_roots").toList().front().toString();
    for (const auto *name : {"review-valid.png", "review-changed.png"})
      QVERIFY(QFile::copy(small_ + "/唯一图片.png", input + "/" + name));
    service->preflight({input + "/review-valid.png", input + "/review-changed.png"}, reviewScope,
       {{"target","png"}}, "{name}-review.{ext}", "skip");
    QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", qPrintable(service->error()), 15000);
    QFile changed(input + "/review-changed.png");
    QVERIFY(changed.open(QIODevice::WriteOnly));
    changed.write("changed after preflight"); changed.close();
    service->submit(true);
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("state") == "partially_succeeded", 15000);
    QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, "tasks")));
    QTRY_VERIFY(item("imageJobsTable"));
    const auto verifyJobChoice = [&] {
      auto *batches = item("conversionBatchList");
      QVERIFY(batches);
      auto *choice = batches->parentItem()->findChild<QQuickItem *>("imageJobChoice");
      QVERIFY(choice);
      auto jobs = service->jobs();
      // The batch selector presents newest first, independently of journal order.
      std::stable_sort(jobs.begin(), jobs.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap().value("created_at").toString() > b.toMap().value("created_at").toString();
      });
      const auto id = service->job().value("id");
      int selected = -1;
      for (qsizetype i = 0; i < jobs.size(); ++i)
        if (jobs[i].toMap().value("id") == id) selected = static_cast<int>(i);
      QVERIFY(selected >= 0);
      QTRY_COMPARE(choice->property("currentIndex").toInt(), selected);
      QTRY_COMPARE(batches->property("currentIndex").toInt(), selected);
      auto *card = qvariant_cast<QQuickItem *>(batches->property("currentItem"));
      QVERIFY(card && card->property("checked").toBool());
      QTRY_VERIFY(item("selectedBatchHeading")->property("text").toString().contains(
          service->job().value("name").toString().isEmpty() ? id.toString() : service->job().value("name").toString()));
      const auto state = service->job().value("state").toString();
      const auto expected = state == "partially_succeeded" ? QString("部分成功") : state == "cancelled" ? QString("已取消") : QString("已中断");
      QTRY_VERIFY(choice->property("displayText").toString().endsWith(expected));
    };
    desktop_->setLanguage("zh-CN");
    verifyJobChoice();
    captureMatrix("partial-tasks");
    const auto partialJob = QJsonObject::fromVariantMap(service->job());
    // Submit actual work and cancel through the visible control. No journal or
    // UI state is fabricated for the cancelled-state evidence.
    QImage cancelImage(2048, 2048, QImage::Format_RGBA8888);
    cancelImage.fill(QColor(73, 127, 201, 255));
    const auto cancelSource = input + "/review-cancel.png";
    QVERIFY(cancelImage.save(cancelSource));
    QStringList cancelInputs;
    for (int i = 0; i < 64; ++i) cancelInputs.append(cancelSource);
    QElapsedTimer cancelPreflightElapsed; cancelPreflightElapsed.start();
    service->preflight(cancelInputs, reviewScope,
       {{"target","png"}, {"png_compression",9}}, "cancel-{index}.{ext}", "skip");
    QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->plan().value("state") == "ready", qPrintable(service->error()), reviewPreflightWaitMs);
    validationWaits["cancel_preflight_elapsed_ms"] = cancelPreflightElapsed.elapsed();
    validationWaits["input_count"] = cancelInputs.size();
    const auto previousJob = service->job().value("id");
    service->submit(true);
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && service->job().value("id") != previousJob, 15000);
    auto *cancelControl = item("cancelImageJob");
    QVERIFY(cancelControl && cancelControl->isVisible() && cancelControl->isEnabled());
    window_->requestActivate();
    QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
    QSignalSpy cancelFrame(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!cancelFrame.isEmpty());
    QSignalSpy cancelledClick(cancelControl, SIGNAL(clicked()));
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
      cancelControl->mapToScene({cancelControl->width()/2, cancelControl->height()/2}).toPoint());
    QCOMPARE(cancelledClick.count(), 1);
    QTRY_VERIFY(service->job().value("cancellation_requested").toBool());
    QTRY_VERIFY_WITH_TIMEOUT(service->job().value("state") == "cancelled" || service->job().value("state") == "partially_succeeded", 15000);
    const auto cancelledJob = QJsonObject::fromVariantMap(service->job());
    const auto cancelledItems = service->job().value("items").toList();
    QVERIFY(std::any_of(cancelledItems.cbegin(), cancelledItems.cend(), [](const auto &entry) { return entry.toMap().value("status") == "cancelled"; }));
    verifyJobChoice();
    captureMatrix("cancelled-tasks");
    evidence_["review_jobs"] = QJsonObject{{"partial",partialJob}, {"cancelled",cancelledJob}};
    // A separate, owned process performs real conversion. Terminating it while
    // running leaves its actual journal for the GUI service to recover.
    const auto recoveryInput = root_ + "/recovery-input";
    const auto recoveryOutput = root_ + "/recovery-output";
    const auto recoverySignal = root_ + "/recovery-producer-ready.json";
    QVERIFY(QDir().mkpath(recoveryInput) && QDir().mkpath(recoveryOutput));
    QVERIFY(QFile::copy(cancelSource, recoveryInput + "/source.png"));
    QProcess producer;
#ifdef Q_OS_WIN
    producer.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) { args->flags |= CREATE_NO_WINDOW; });
#endif
    const auto stopProducer = qScopeGuard([&] { if (producer.state() != QProcess::NotRunning) { producer.kill(); producer.waitForFinished(5000); } });
    QElapsedTimer producerSignalElapsed; producerSignalElapsed.start();
    producer.start(QCoreApplication::applicationFilePath(), {"--recovery-producer", recoveryInput, recoveryOutput, recoverySignal});
    QTRY_VERIFY2_WITH_TIMEOUT(QFile::exists(recoverySignal), producer.readAll().constData(), reviewProducerSignalWaitMs);
    QFile signal(recoverySignal);
    // Windows may expose the committed name before a transient exclusive
    // handle is released. Wait for readability as well as atomic publication.
    QTRY_VERIFY2_WITH_TIMEOUT(signal.isOpen() || signal.open(QIODevice::ReadOnly), qPrintable(signal.errorString()), 5000);
    QJsonParseError signalError;
    const auto runningJob = QJsonDocument::fromJson(signal.readAll(), &signalError).object();
    signal.close();
    QVERIFY2(signalError.error == QJsonParseError::NoError, qPrintable(signalError.errorString()));
    QCOMPARE(runningJob.value("state").toString(), QString("running"));
    validationWaits["producer_signal_elapsed_ms"] = producerSignalElapsed.elapsed();
    producer.kill();
    QTRY_COMPARE(producer.state(), QProcess::NotRunning);
    QCOMPARE(producer.exitStatus(), QProcess::CrashExit);
    service->configureScope({{"input_roots",QStringList{recoveryInput}}, {"output_roots",QStringList{recoveryOutput}}, {"allow_overwrite",false}});
    QTRY_VERIFY2_WITH_TIMEOUT(!service->busy() && service->error().isEmpty(), qPrintable(service->error()), 15000);
    service->selectJob(runningJob.value("id").toString());
    QTRY_COMPARE(service->job().value("state").toString(), QString("interrupted"));
    const auto interruptedItems = service->job().value("items").toList();
    QVERIFY(std::any_of(interruptedItems.cbegin(), interruptedItems.cend(), [](const auto &entry) { return entry.toMap().value("status") == "interrupted"; }));
    verifyJobChoice();
    const auto outputCount = QDir(recoveryOutput).entryList(QDir::Files).size();
    captureMatrix("recovered-tasks");
    QCOMPARE(QDir(recoveryOutput).entryList(QDir::Files).size(), outputCount);
    evidence_["review_recovery"] = QJsonObject{{"before_termination",runningJob}, {"recovered",QJsonObject::fromVariantMap(service->job())}, {"output_files",outputCount}, {"producer_exit_status",static_cast<int>(producer.exitStatus())}};
    workspace->setProperty("tasksVisible", false);
    window_->resize(1600,900); desktop_->setLanguage("zh-CN");
    evidence_["review_sources"] = sources;
#else
    QSKIP("Image UI is not compiled into this build");
#endif
  }

  void imageMixedPerformance() {
#if defined(FORMAVIEW_IMAGE_UI) && defined(Q_OS_WIN)
    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    auto *service = qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(session && service);
    auto *workspace = item("workspace");
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("focusMode", false);
    window_->resize(1600, 900);
    desktop_->navigate(fixture_);
    QTRY_COMPARE(desktop_->directory(), fixture_);
    QTRY_VERIFY(idle());
    QStringList paths;
    std::array<std::shared_ptr<const ImagePixels>, 2> cached;
    for (int i = 0; i < 2; ++i) {
      QImage image(1024, 1024, QImage::Format_RGB32);
      image.fill(i == 0 ? Qt::yellow : Qt::cyan);
      paths.append(small_ + QString("/cache-performance-%1.bmp").arg(i));
      QVERIFY(image.save(paths.back()));
      desktop_->openPath(paths.back());
      QTRY_VERIFY_WITH_TIMEOUT(
          !session->busy() && session->path() == paths.back(), 10000);
      QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
      cached[static_cast<std::size_t>(i)] = session->pixels();
    }
    auto *view = qobject_cast<ImageView *>(item("imageViewport"));
    QVERIFY(view);
    const auto source = small_ + "/mixed-load.bmp";
    {
      QImage image(2048, 2048, QImage::Format_RGB32);
      quint32 state = 0x4d3035U;
      for (int y = 0; y < image.height(); ++y) {
        auto *row = reinterpret_cast<QRgb *>(image.scanLine(y));
        for (int x = 0; x < image.width(); ++x) {
          state = state * 1664525U + 1013904223U;
          row[x] = 0xff000000U | (state & 0xffffffU);
        }
      }
      QVERIFY(image.save(source));
    }
    const auto output = root_ + "/mixed-output";
    QVERIFY(QDir().mkpath(output));
    const QVariantMap scope{{"input_roots", QVariantList{small_}},
                            {"output_roots", QVariantList{output}},
                            {"allow_overwrite", false}};
    QStringList inputs;
    for (int i = 0; i < 8; ++i)
      inputs.append(source);
    service->invalidatePlan();
    service->preflight(inputs, scope,
                       {{"target", "png"}, {"png_compression", 9}},
                       "mixed-{index}.{ext}", "skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() &&
                                 service->plan().value("state") != "planning",
                             30000);
    QVERIFY2(service->error().isEmpty(), qPrintable(service->error()));
    QVERIFY2(service->plan().value("state") == "ready",
             qPrintable(QString::fromUtf8(
                 QJsonDocument::fromVariant(service->plan()).toJson())));
    view->forceActiveFocus();
    window_->requestActivate();
    const auto hwnd = reinterpret_cast<HWND>(window_->winId());
    const auto foregroundThread =
        GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const bool attached =
        foregroundThread != GetCurrentThreadId() &&
        AttachThreadInput(GetCurrentThreadId(), foregroundThread, TRUE);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    if (attached)
      AttachThreadInput(GetCurrentThreadId(), foregroundThread, FALSE);
    const auto restoreTopmost = qScopeGuard([&] {
      SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    });
    QTRY_VERIFY(GetForegroundWindow() == hwnd && view->hasActiveFocus());
    service->submit(true);
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && !service->job().isEmpty(),
                             10000);
    QVERIFY2(service->error().isEmpty(), qPrintable(service->error()));
    auto *measured =
        static_cast<MeasuredApplication *>(QCoreApplication::instance());
    measured->maxEventMs = 0;
    measured->events = measured->over100ms = 0;
    measured->slowEvents = {};
    measured->measure = true;
    const auto stopMeasurement =
        qScopeGuard([&] { measured->measure = false; });
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    bool pending = false, ready = false, native = false;
    int expected = -1;
    quint64 sequence = 0;
    std::atomic<quint64> changed{0}, synchronized{0}, swapped{0};
    auto started = std::chrono::steady_clock::now();
    std::vector<double> cacheTimes, inputTimes;
    auto mark = [&] {
      if (pending &&
          ((!native && !session->busy() &&
            session->pixels() == cached[static_cast<std::size_t>(expected)]) ||
           (native && session->display().value("channel").toInt() == expected)))
        changed.store(sequence);
    };
    const auto loaded = connect(session, &ImageSession::changed, this, mark);
    const auto display =
        connect(session, &ImageSession::displayChanged, this, mark);
    const auto synced = connect(
        window_, &QQuickWindow::afterSynchronizing, window_,
        [&] { synchronized.store(changed.load()); }, Qt::DirectConnection);
    const auto directlySwapped = connect(
        window_, &QQuickWindow::frameSwapped, window_,
        [&] { swapped.store(synchronized.load()); }, Qt::DirectConnection);
    const auto frame = connect(
        window_, &QQuickWindow::frameSwapped, this,
        [&] {
          if (pending && swapped.load() == sequence) {
            (native ? inputTimes : cacheTimes)
                .push_back(std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - started)
                               .count());
            ready = true;
            pending = false;
            loop.quit();
          }
        },
        Qt::QueuedConnection);
    const auto disconnectAll = qScopeGuard([&] {
      disconnect(loaded);
      disconnect(display);
      disconnect(synced);
      disconnect(directlySwapped);
      disconnect(frame);
    });
    int cacheOverlap = 0, inputOverlap = 0;
    for (int i = 0; i < 160; ++i) {
      if (i == 40) {
        // Cache setup can outlive foreground ownership. Prepare the native
        // phase outside its timed samples; never send keys to another app.
        measured->measure = false;
        view->forceActiveFocus();
        window_->requestActivate();
        const auto currentForegroundThread =
            GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
        const bool inputAttached = currentForegroundThread != GetCurrentThreadId() &&
            AttachThreadInput(GetCurrentThreadId(), currentForegroundThread, TRUE);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
        if (inputAttached)
          AttachThreadInput(GetCurrentThreadId(), currentForegroundThread, FALSE);
        QTRY_VERIFY(GetForegroundWindow() == hwnd && view->hasActiveFocus());
        measured->measure = true;
      }
      native = i >= 40;
      expected = i % 2;
      if (i % 20 == 0)
        desktop_->refresh();
      if (service->job().value("state") == "running" ||
          service->job().value("state") == "queued")
        ++(native ? inputOverlap : cacheOverlap);
      ready = false;
      ++sequence;
      started = std::chrono::steady_clock::now();
      pending = true;
      if (!native)
        session->open(paths[expected]);
      else {
        QVERIFY2(GetForegroundWindow() == hwnd && view->hasActiveFocus(),
                 "Native input interrupted: test window lost foreground or image focus");
        INPUT events[2]{};
        events[0].type = INPUT_KEYBOARD;
        events[0].ki.wVk = expected == 0 ? 'R' : 'G';
        events[1] = events[0];
        events[1].ki.dwFlags = KEYEVENTF_KEYUP;
        QCOMPARE(SendInput(2, events, sizeof(INPUT)), UINT(2));
      }
      timeout.start(3000);
      if (!ready)
        loop.exec();
      timeout.stop();
      if (!ready) {
        evidence_["image_mixed_timeout"] = QJsonObject{
            {"iteration", i}, {"native", native}, {"expected", expected},
            {"changed", static_cast<qint64>(changed.load())},
            {"synchronized", static_cast<qint64>(synchronized.load())},
            {"sequence", static_cast<qint64>(sequence)},
            {"channel", session->display().value("channel").toInt()},
            {"cache_pointer_matches", session->pixels() == cached[static_cast<std::size_t>(expected)]},
            {"busy", session->busy()}, {"visible", view->isVisible()},
            {"active_focus", view->hasActiveFocus()},
            {"focus_item", window_->activeFocusItem() ? window_->activeFocusItem()->objectName() : QString()},
            {"foreground", GetForegroundWindow() == hwnd}};
      }
      QVERIFY2(ready, "Image change did not reach a synchronized frame");
    }
    const auto summarize = [](std::vector<double> values) {
      QJsonArray raw;
      for (const auto value : values)
        raw.append(value);
      std::sort(values.begin(), values.end());
      return QJsonObject{
          {"samples", static_cast<int>(values.size())},
          {"samples_ms", raw},
          {"p95_ms",
           values[static_cast<std::size_t>(std::ceil(values.size() * .95)) -
                  1]},
          {"p99_ms",
           values[static_cast<std::size_t>(std::ceil(values.size() * .99)) -
                  1]},
          {"max_ms", values.back()}};
    };
    const auto cacheSummary = summarize(cacheTimes),
               inputSummary = summarize(inputTimes);
    evidence_["image_mixed_load"] = QJsonObject{
        {"cache", cacheSummary},
        {"native_input", inputSummary},
        {"cache_samples_during_observed_running_job", cacheOverlap},
        {"input_samples_during_observed_running_job", inputOverlap},
        {"main_thread_max_ms", measured->maxEventMs},
        {"main_thread_over_100ms", measured->over100ms},
        {"slow_events", measured->slowEvents},
        {"dpr", window_->effectiveDevicePixelRatio()},
        {"boundary",
         "40 verified cache-pointer hits (1024x1024 RGB) and 120 native R/G "
         "inputs to frameSwapped after generation sync, including GUI "
         "callback; concurrent eight 2048x2048 PNG writes and eight "
         "10,024-entry directory rescans; not GPU presentation time"}};
    measured->measure = false;
    QTRY_VERIFY_WITH_TIMEOUT(service->job().value("state") == "succeeded",
                             30000);
    QCOMPARE(service->job().value("items").toList().size(), 8);
    for (const auto &entry : service->job().value("items").toList())
      QCOMPARE(entry.toMap().value("status").toString(), QString("succeeded"));
    QVERIFY(cacheOverlap > 0 && inputOverlap > 0);
    QVERIFY2(cacheSummary.value("p95_ms").toDouble() <= 150,
             "Cached image switch P95 exceeds 150ms");
    QVERIFY2(inputSummary.value("p95_ms").toDouble() <= 50,
             "Image native input P95 exceeds 50ms");
    QVERIFY2(inputSummary.value("p99_ms").toDouble() <= 100,
             "Image native input P99 exceeds 100ms");
    QCOMPARE(measured->over100ms, 0);
    desktop_->clearAsset();
#endif
  }
  void thumbnailBudget() {
    auto provider = ThumbnailProvider{};
    for (auto i = 0; i < 800; ++i) {
      const auto id = QString::fromLatin1(
                          QUrl::toPercentEncoding(small_ + "/唯一图片.png").toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals)) +
                      "?version=" + QString::number(i);
      const auto response = std::unique_ptr<QQuickImageResponse>(provider.requestImageResponse(id, QSize(8192,8192)));
      QSignalSpy done(response.get(), &QQuickImageResponse::finished);
      QVERIFY(done.wait(10000));
      QVERIFY2(response->errorString().isEmpty(), qPrintable(response->errorString()));
      const auto factory = std::unique_ptr<QQuickTextureFactory>(response->textureFactory());
      const auto image = factory->image();
      QVERIFY(!image.isNull());
      QVERIFY(image.width() <= 160 && image.height() <= 120);
      QVERIFY(provider.cacheKiB() <= 32768);
    }
    evidence_["thumbnail_cache_after_800_revisions_kib"] = provider.cacheKiB();
    provider.clear();
    QCOMPARE(provider.cacheKiB(), 0);
    const auto invalid = std::unique_ptr<QQuickImageResponse>(provider.requestImageResponse(
        QString::fromLatin1(QUrl::toPercentEncoding(small_ + "/missing.png").toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals)), {}));
    QSignalSpy done(invalid.get(), &QQuickImageResponse::finished);
    QVERIFY(done.wait(10000));
    QVERIFY(!invalid->errorString().isEmpty());
  }
  void externalThumbnailViews() {
    const auto path = qEnvironmentVariable("FORMAVIEW_THUMBNAIL_FIXTURE");
    if (path.isEmpty()) QSKIP("Set FORMAVIEW_THUMBNAIL_FIXTURE to test a real asset");
    const QFileInfo file(path);
    QVERIFY(file.isFile());
    desktop_->navigate(file.absolutePath());
    for (const auto *mode : {"tiles", "thumbnails"}) {
      desktop_->preference("fileViewMode", mode);
      const auto thumb = [&]() -> QQuickItem * {
        for (auto *entry : visualItems(window_->contentItem(), "fileDelegate"))
          if (entry->isVisible() && entry->property("fileName") == file.fileName())
            return visualItems(entry, "fileThumbnail").value(0);
        return nullptr;
      };
      QTRY_VERIFY_WITH_TIMEOUT(thumb() && thumb()->property("status").toInt() == 1, 15000);
      QVERIFY(thumb()->property("paintedWidth").toReal() > 0);
      save(QString("external-thumbnail-") + mode);
    }
  }

  void fileScrollAndResize_data() {
    QTest::addColumn<QString>("mode");
    for (const char *mode : {"list", "tiles", "thumbnails"}) QTest::newRow(mode) << QString(mode);
  }
  void fileScrollAndResize() {
    QFETCH(QString, mode);
    window_->resize(1600, 900);
    desktop_->preference("fileWidth", 220);
    desktop_->navigate(fixture_);
    QTRY_VERIFY(desktop_->count() > 1000 && idle());
    desktop_->preference("fileViewMode", mode);
    auto *files = item("filesPane");
    auto *split = item("filesPaneSplitterMouseArea");
    QVERIFY(files && split);
    QTRY_COMPARE(qRound(files->width()), 220);
    auto *view = item(mode == "list" ? "fileList" : "fileGrid");
    QVERIFY(view);
    QTRY_VERIFY(view->property("contentHeight").toDouble() > 2 * view->height());
    QTRY_VERIFY(!files->property("restorePending").toBool());
    QQuickItem *bar{};
    for (auto *child : view->findChildren<QQuickItem *>())
      if (child->inherits("QQuickScrollBar")) { bar = child; break; }
    if (!bar) bar = item(mode == "list" ? "fileListScroll" : "fileGridScroll");
    QVERIFY(bar);
    auto *thumb = bar->property("contentItem").value<QQuickItem *>();
    QVERIFY(thumb);
    const auto start = thumb->mapToScene(thumb->boundingRect().center()).toPoint();
    const double initialY = view->property("contentY").toDouble();
    const auto width = files->width();
    QTest::mouseMove(window_, start);
    QTest::mousePress(window_, Qt::LeftButton, {}, start);
    const auto end = start + QPoint(0, 65);
    QTest::mouseMove(window_, end, 25);
    QTest::mouseRelease(window_, Qt::LeftButton, {}, end);
    QTRY_VERIFY(view->property("contentY").toDouble() > initialY + 20);
    QCOMPARE(files->width(), width);
    const double afterScroll = view->property("contentY").toDouble();
    const auto handle = split->mapToScene(split->boundingRect().center()).toPoint();
    QTest::mousePress(window_, Qt::LeftButton, {}, handle);
    QTest::mouseMove(window_, handle + QPoint(24, 0), 25);
    QTest::mouseRelease(window_, Qt::LeftButton, {}, handle + QPoint(24, 0));
    QTRY_VERIFY(files->width() > width + 15);
    // A relayout can align a fractional scroll position to the nearest pixel.
    QVERIFY(std::abs(view->property("contentY").toDouble() - afterScroll) <= 0.5);
    qInfo() << mode << "DPR" << window_->devicePixelRatio() << "scroll Y" << initialY << afterScroll
            << "panel width" << width << files->width();
    if (mode == "thumbnails") save("file-scroll-and-divider");
  }

  void fileTypeIconsWorkflow() {
    const auto restore = qScopeGuard([&] { desktop_->filter("", 0, 0); desktop_->preference("fileViewMode", "list"); QMetaObject::invokeMethod(item("workspaceTab-assets"), "clicked"); });
    const auto folder = root_ + "/category-icons";
    QVERIFY(QDir().mkpath(folder + "/directory"));
    const QStringList files{"image.png", "video.flv", "model.fbx", "motion.psa", "unknown.xyz"};
    for (const auto &name : files) {
      QFile file(folder + "/" + name); QVERIFY(file.open(QIODevice::WriteOnly)); file.write("placeholder");
    }
    desktop_->navigate(folder);
    QTRY_VERIFY(idle() && desktop_->directory() == folder);
    desktop_->filter("",5,0);
    QTRY_COMPARE(desktop_->count(), 6);
    QTRY_VERIFY(idle());
    QMetaObject::invokeMethod(item("workspaceTab-assets"), "clicked"); desktop_->preference("fileViewMode", "list");
    const QMap<QString, QString> expected{{"image.png","image"}, {"video.flv","video"}, {"model.fbx","model"}, {"motion.psa","model"}, {"unknown.xyz",""}, {"directory",""}};
    const auto entryFor = [&](const QString &name) -> QQuickItem * {
      for (auto *entry : visualItems(window_->contentItem(),"fileDelegate"))
        if (entry->property("fileName").toString() == name) return entry;
      return nullptr;
    };
    for (auto it = expected.cbegin(); it != expected.cend(); ++it) {
      QTRY_VERIFY(entryFor(it.key()));
      auto *icon = entryFor(it.key())->findChild<QQuickItem *>("fileTypeIcon"); QVERIFY(icon);
      QCOMPARE(icon->property("category").toString(), it.value());
      if (!it.value().isEmpty()) {
        auto *raster = icon->findChild<QQuickItem *>("fileTypeRaster"); QVERIFY(raster);
        QTRY_COMPARE(raster->property("status").toInt(), 1);
        QVERIFY(icon->property("rasterSize").toInt() >= icon->property("size").toInt()*window_->devicePixelRatio());
      }
    }
    save("file-category-list");
    QVERIFY(QMetaObject::invokeMethod(item("workspaceTab-browse"), "clicked"));
    auto *library = item("libraryWorkspace"); QVERIFY(library);
    QVERIFY(QMetaObject::invokeMethod(library,"choose",Q_ARG(QString,"directory")));
    QTRY_VERIFY(visualItems(library,"libraryCard").size() == 6);
    for (auto *card : visualItems(library,"libraryCard")) {
      auto *fallback = card->findChild<QQuickItem *>("libraryFallback"); QVERIFY(fallback);
      QCOMPARE(fallback->property("category").toString(), expected.value(card->property("name").toString()));
      QTRY_VERIFY(fallback->isVisible());
    }
    QTest::qWait(100);
    save("file-category-grid");
  }
  void imageThumbnailsWorkflow() {
    const auto restoreList = qScopeGuard([&] { desktop_->preference("thumbnails", false); });
    const auto folder = root_ + "/thumbnail-ui";
    QVERIFY(QDir().mkpath(folder));
    QImage image(4096,4096,QImage::Format_RGBA8888);
    image.fill(QColor(40,170,80,180));
    const auto source = folder + "/01 中文 #100%25.png";
    QVERIFY(image.save(source));
    image = {};
    QFile bad(folder + "/02 broken.png"); QVERIFY(bad.open(QIODevice::WriteOnly)); bad.write("broken"); bad.close();
    QFile model(folder + "/03 model.obj"); QVERIFY(model.open(QIODevice::WriteOnly)); model.write("# synthetic"); model.close();
    desktop_->navigate(folder); desktop_->filter("",0,0);
    QTRY_COMPARE(desktop_->count(),3); QTRY_VERIFY(idle());
    desktop_->preference("thumbnails",true);
    auto delegate = [&](const QString &name) -> QQuickItem * {
      for (auto *entry : visualItems(window_->contentItem(),"fileDelegate"))
        if (entry->property("fileName").toString() == name) return entry;
      return nullptr;
    };
    QTRY_VERIFY(delegate("01 中文 #100%25.png"));
    auto *first = delegate("01 中文 #100%25.png");
    QCOMPARE(first->property("fileKind").toString(),QString("image"));
    auto thumbs = visualItems(first,"fileThumbnail"); QVERIFY(!thumbs.empty());
    QTRY_COMPARE_WITH_TIMEOUT(thumbs.front()->property("status").toInt(),1,10000);
    QTRY_VERIFY(delegate("02 broken.png"));
    const auto failed = visualItems(delegate("02 broken.png"), "thumbnailFallback");
    QVERIFY(!failed.empty());
    QTRY_VERIFY(failed.front()->isVisible() && failed.front()->property("category") == "image");
    auto models = visualItems(delegate("03 model.obj"),"fileThumbnail"); QVERIFY(!models.empty());
    QCOMPARE(models.front()->property("source").toUrl(),QUrl{});
    if (!workflowHeadless()) save("thumbnails-ready-and-failed");
    // Switching views releases the grid's images, then returning creates only
    // the current folder's requests. List selection/navigation remain usable.
    desktop_->preference("thumbnails",false);
    QTRY_VERIFY(item("fileList")->isVisible());
    desktop_->select(0); QCOMPARE(desktop_->selectedCount(),1);
    desktop_->preference("thumbnails",true);
    // Earlier source-order cases add inputs to small_; this navigation oracle
    // needs its own directory containing exactly the one expected thumbnail.
    const auto singleFolder = root_ + "/thumbnail-single";
    QVERIFY(QDir().mkpath(singleFolder));
    QVERIFY(QFile::copy(small_ + "/唯一图片.png", singleFolder + "/唯一图片.png"));
    desktop_->navigate(singleFolder);
    QTRY_COMPARE(desktop_->directory(),singleFolder); QTRY_COMPARE(desktop_->count(),1);
    QTRY_VERIFY(delegate("唯一图片.png"));
    auto current = visualItems(delegate("唯一图片.png"),"fileThumbnail"); QVERIFY(!current.empty());
    QTRY_COMPARE_WITH_TIMEOUT(current.front()->property("status").toInt(),1,10000);
    desktop_->preference("thumbnails",false);
  }
  void measuredDeferredDeleteIsSafe() {
    struct SlowDelete final : QObject { ~SlowDelete() override { QThread::msleep(12); } };
    auto *measured=static_cast<MeasuredApplication *>(QCoreApplication::instance());
    const auto wasMeasuring=measured->measure;
    const auto restore=qScopeGuard([&] { measured->measure=wasMeasuring; });
    measured->slowEvents={};
    measured->measure=true;
    QPointer<QObject> object=new SlowDelete;
    object->deleteLater();
    QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
    QVERIFY(object.isNull());
    QVERIFY(std::any_of(measured->slowEvents.begin(),measured->slowEvents.end(),[](const auto &value) {
      const auto row=value.toObject();
      return row.value("type").toInt()==QEvent::DeferredDelete && row.value("receiver")=="<destroyed>";
    }));
  }
  void nativeInputPerformance() {
#ifdef Q_OS_WIN
    const auto rescanText=qEnvironmentVariable("FORMAVIEW_NATIVE_RESCANS");
    const int rescans=rescanText.isEmpty()?8:rescanText.toInt();
    QVERIFY(rescans==0 || rescans==1 || rescans==8);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("focusMode", false);
    workspace->setProperty("filesVisible", true);
    window_->resize(1600, 900);
    desktop_->navigate(fixture_);
    QTRY_COMPARE_WITH_TIMEOUT(desktop_->directory(), fixture_, 10000);
    desktop_->filter("", 0, 0);
    QTRY_COMPARE_WITH_TIMEOUT(desktop_->count(), 10024, 10000);
    desktop_->select(0);
    QTRY_VERIFY(idle());
    auto *list = item("fileList");
    QVERIFY(list);
    list->forceActiveFocus();
    window_->requestActivate();
    QTRY_VERIFY(list->hasActiveFocus());
    qInfo() << "native focus" << list << list->isVisible() << desktop_->count()
            << desktop_->currentIndex();
    const auto hwnd = reinterpret_cast<HWND>(window_->winId());
    const auto foregroundThread =
        GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const auto attached =
        foregroundThread != GetCurrentThreadId() &&
        AttachThreadInput(GetCurrentThreadId(), foregroundThread, TRUE);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd);
    BringWindowToTop(hwnd);
    SetFocus(hwnd);
    if (attached)
      AttachThreadInput(GetCurrentThreadId(), foregroundThread, FALSE);
    const auto restoreTopmost = qScopeGuard([&] {
      SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    });
    QTRY_VERIFY_WITH_TIMEOUT(GetForegroundWindow() == hwnd, 3000);
    receivedKeys_.clear();
    window_->installEventFilter(this);
    const auto removeFilter = qScopeGuard([&] { window_->removeEventFilter(this); });
    QTest::keyClick(window_, Qt::Key_Down);
    QTRY_COMPARE(desktop_->currentIndex(), 1);
    auto *measured =
        static_cast<MeasuredApplication *>(QCoreApplication::instance());
    measured->events = measured->over100ms = 0;
    measured->maxEventMs = 0;
    measured->slowEvents = {};
    measured->measure = true;
    const auto stopMeasurement =
        qScopeGuard([measured] { measured->measure = false; });
    std::vector<double> samples;
    QJsonArray stageRows;
    auto pending = false;
    auto frameReady = false;
    auto previous = -1;
    std::atomic<quint64> changed{0}, synchronized{0};
    quint64 sequence{};
    using Clock = std::chrono::steady_clock;
    const auto nowNs=[] {return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();};
    struct FeedbackTimes {std::mutex mutex;quint64 expected{};qint64 syncNs{},swapNs{},selectNs{};};
    const auto feedback=std::make_shared<FeedbackTimes>();
    bool beginActive{},beginExposed{};
    auto start = Clock::now();
    QEventLoop feedbackLoop;
    QTimer feedbackTimeout;
    feedbackTimeout.setSingleShot(true);
    connect(&feedbackTimeout, &QTimer::timeout, &feedbackLoop,
            &QEventLoop::quit);
    auto stateConnection =
        connect(desktop_.get(), &Desktop::changed, this, [&] {
          if (pending && desktop_->currentIndex() != previous) {
            std::lock_guard guard(feedback->mutex);
            if(!feedback->selectNs)feedback->selectNs=nowNs();
            changed.store(sequence);
          }
        });
    auto syncConnection = connect(
        window_, &QQuickWindow::afterSynchronizing, window_,
        [&] { const auto value=changed.load();synchronized.store(value);
          std::lock_guard guard(feedback->mutex);
          if(value && value==feedback->expected && !feedback->syncNs)feedback->syncNs=nowNs();
        }, Qt::DirectConnection);
    const auto directSwapConnection=connect(window_,&QQuickWindow::frameSwapped,window_,[&] {
      std::lock_guard guard(feedback->mutex);
      if(feedback->expected && synchronized.load()==feedback->expected && !feedback->swapNs)feedback->swapNs=nowNs();
    },Qt::DirectConnection);
    auto connection = connect(
        window_, &QQuickWindow::frameSwapped, this,
        [&] {
          if (pending && synchronized.load() == sequence) {
            std::lock_guard feedbackGuard(feedback->mutex);
            // A queued notification for an older frame can arrive after the
            // next generation synchronizes. Require its actual matching swap.
            if(!feedback->swapNs)return;
            samples.push_back(
                std::chrono::duration<double, std::milli>(Clock::now() - start)
                    .count());
            const auto base=std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
            const auto offset=[&](qint64 stamp){return stamp?QJsonValue(double(stamp-base)/1e6):QJsonValue(QJsonValue::Null);};
            stageRows.append(QJsonObject{{"iteration",static_cast<int>(sequence)-1},
              {"dispatch_ms",offset(measured->nativeDownNs)}, {"selection_ms",offset(feedback->selectNs)},
              {"synchronized_ms",offset(feedback->syncNs)}, {"swap_signal_ms",offset(feedback->swapNs)},
              {"gui_callback_ms",samples.back()}, {"active_begin",beginActive},{"active_end",window_->isActive()},
              {"exposed_begin",beginExposed},{"exposed_end",window_->isExposed()}});
            pending = false;
            frameReady = true;
            feedbackLoop.quit();
          }
        },
        Qt::QueuedConnection);
    const auto disconnectAll = qScopeGuard([&] {
      disconnect(connection);
      disconnect(syncConnection);
      disconnect(stateConnection);
      disconnect(directSwapConnection);
    });
    // Native OS injection to QML selection repaint, not event-loop timer
    // latency.
    for (auto i = 0; i < 160; ++i) {
      if (rescans && i % (160/rescans) == 0)
        desktop_->refresh();
      // SendInput targets the foreground window. Check its destination before
      // starting the clock so a focus change cannot send an arrow to another app.
      if (GetForegroundWindow() != hwnd)
        window_->requestActivate();
      QTRY_VERIFY_WITH_TIMEOUT(GetForegroundWindow() == hwnd, 3000);
      previous = desktop_->currentIndex();
      frameReady = false;
      ++sequence;
      measured->nativeDownNs=0;
      {std::lock_guard guard(feedback->mutex);feedback->selectNs=0;feedback->syncNs=0;feedback->swapNs=0;feedback->expected=sequence;}
      beginActive=window_->isActive();beginExposed=window_->isExposed();
      start = Clock::now();
      pending = true;
      INPUT events[2]{};
      events[0].type = INPUT_KEYBOARD;
      events[0].ki.wVk = VK_DOWN;
      events[1] = events[0];
      events[1].ki.dwFlags = KEYEVENTF_KEYUP;
      QCOMPARE(SendInput(2, events, sizeof(INPUT)), UINT(2));
      // Use the normal continuous event dispatcher. QTest's polling waits
      // sleep between processEvents calls and can add artificial input delay.
      feedbackTimeout.start(3000);
      if (!frameReady)
        feedbackLoop.exec();
      feedbackTimeout.stop();
      QVERIFY2(
          desktop_->currentIndex() != previous,
          qPrintable(
              QString("iteration=%1 previous=%2 current=%3 keys=%4 focus=%5")
                  .arg(i)
                  .arg(previous)
                  .arg(desktop_->currentIndex())
                  .arg(receivedKeys_.size())
                  .arg(window_->activeFocusItem()
                           ? window_->activeFocusItem()->objectName()
                           : "null")));
      QVERIFY(frameReady);
    }
    disconnect(connection);
    disconnect(syncConnection);
    disconnect(stateConnection);
    disconnect(directSwapConnection);
    QJsonArray rawSamples;
    for (const auto value : samples)
      rawSamples.append(value);
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&](double p) {
      return samples[static_cast<size_t>(
                         std::ceil(p * static_cast<double>(samples.size()))) -
                     1];
    };
    evidence_["native_input"] = QJsonObject{
        {"samples", static_cast<int>(samples.size())},
        {"samples_ms", rawSamples},
        {"rescan_requests", rescans},
        {"stage_rows", stageRows},
        {"p95_ms", percentile(.95)},
        {"p99_ms", percentile(.99)},
        {"max_ms", samples.back()},
        {"boundary",
         "SendInput start to frameSwapped queued notification after selection "
         "generation synchronized; configured rescan requests scheduled across 160 inputs; includes "
         "GUI callback delivery; not GPU presentation timestamp"}};
    evidence_["main_thread_events"] = QJsonObject{
        {"observations", measured->events},
        {"max_ms", measured->maxEventMs},
        {"over_100ms", measured->over100ms},
        {"boundary",
         "QGuiApplication::notify wall time during native input workload; "
         "excludes idle wait; nested events may overlap"}};
    evidence_["slow_event_diagnostics"] = measured->slowEvents;
    evidence_["gpu_before_release"] = gpuMemory();
    // Preserve latency evidence even if a later GUI case crashes.
    QFile nativeReport(root_ + "/native-input-measurement.json");
    QVERIFY(nativeReport.open(QIODevice::WriteOnly));
    nativeReport.write(QJsonDocument(QJsonObject{
        {"native_input", evidence_["native_input"]},
        {"main_thread_events", evidence_["main_thread_events"]},
        {"slow_events", measured->slowEvents}}).toJson());
    nativeReport.close();
    // Preserve measured failures; ordinary hardware is not represented by this
    // host.
    QVERIFY2(percentile(.95) <= 50, "Native input P95 exceeds 50ms");
    QVERIFY2(percentile(.99) <= 100, "Native input P99 exceeds 100ms");
    QCOMPARE(measured->over100ms, 0);
#endif
  }
#ifdef FORMAVIEW_MODEL_UI
  void modelOpenKeepsPreviewPane() {
    try {
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    desktop_->clearAsset();
    QTRY_VERIFY(!item("modelPane"));
    // Fixture contract: readable OBJ markers with no geometry, so parsing fails.
    for (int i = 0; i < 2; ++i) {
      QFile marker(fixture_ + QString("/asset%1.obj").arg(i));
      QVERIFY(marker.open(QIODevice::ReadOnly));
      QCOMPARE(marker.readAll(), QByteArray("# metadata test\n"));
    }
    desktop_->openPath(fixture_ + "/asset0.obj");
    QTRY_COMPARE(session->path(),fixture_ + "/asset0.obj");
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && !session->error().isEmpty(), 10000);
    auto *loader=window_->findChild<QObject *>("modelPaneLoader");
    QVERIFY(loader);
    QTRY_COMPARE(loader->property("status").toInt(),1); // Loader.Ready: Connections installed.
    QTRY_VERIFY(item("modelPane"));
    const QPointer<QQuickItem> pane = item("modelPane");
    QVERIFY(pane);
    auto *view = window_->findChild<ModelView *>("modelViewport");
    QVERIFY(view);
    for (int i = 0; i < 10; ++i) {
      const auto path = fixture_ + QString("/asset%1.obj").arg(i % 2);
      pane->setProperty("previewMode", 3);
      pane->setProperty("showGrid", true);
      pane->setProperty("showAxes", true);
      pane->setProperty("showUV", false);
      view->orbit(20, 10);
      view->zoomBy(2);
      session->open(path);
      QVERIFY(session->busy());
      QVERIFY2(pane, "A new model open must not destroy the preview during reset");
      QCOMPARE(item("modelPane"), pane.data());
      QVERIFY(!pane->property("wireframe").toBool());
      QVERIFY(!pane->property("showGrid").toBool());
      QVERIFY(!pane->property("showAxes").toBool());
      QVERIFY(pane->property("showUV").toBool());
      QVERIFY(view->cameraState().value("automatic").toBool());
      QCOMPARE(view->cameraState().value("yaw").toDouble(), 38.2);
      QCOMPARE(session->path(), path);
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && !session->error().isEmpty(), 10000);
      QCOMPARE(item("modelPane"), pane.data());
    }
    const QString sampleRoot = (requireFixture("FORMAVIEW_PSK_FIXTURES") + "/");
    for (const auto &name : {QString("Suzanne.psk"), QString("CS_Sarge_S0_Skelmesh.pskx")}) {
      view->panBy(20, 10);
      view->zoomBy(2);
      session->open(sampleRoot + name);
      QVERIFY(session->busy());
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(), 10000);
      QVERIFY(session->error().isEmpty());
      QCOMPARE(item("modelPane"), pane.data());
      QVERIFY(view->cameraState().value("automatic").toBool());
      QCOMPARE(view->cameraState().value("yaw").toDouble(), 38.2);
    }
    session->clear();
    QTRY_VERIFY(pane.isNull());
    session->open(sampleRoot + "Suzanne.psk");
    QVERIFY(session->busy());
    session->open(QString{});
    QVERIFY(!session->busy() && !session->available() && session->path().isEmpty());
    QTest::qWait(100);
    QVERIFY(!session->busy() && !session->available() && session->path().isEmpty());
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelFocusRestoreRails() {
    try {
    const QDir fixtures(requireFixture("FORMAVIEW_MODEL_FIXTURES"));
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    auto *workspace = item("workspace");
    QVERIFY(session && workspace && fixtures.exists("external.gltf"));
    workspace->setProperty("focusMode", false);
    desktop_->setLanguage("zh-CN");
    desktop_->preference("filesVisible", true);
    desktop_->preference("inspectorMode", "auto");
    desktop_->openPath(fixtures.filePath("external.gltf"));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(), 10000);
    // Inspection and directory scanning finish independently. Capture the
    // focus-restoration baseline only after both refer to the target asset.
    QTRY_COMPARE(session->path(), fixtures.filePath("external.gltf"));
    QTRY_VERIFY(idle() && desktop_->directory() == fixtures.absolutePath());
    session->setMode(0);
    QTRY_VERIFY(item("modelViewport"));
    auto *view = qobject_cast<ModelView *>(item("modelViewport"));
    QVERIFY(view);
    view->orbit(27, -13);
    view->panBy(18, -9);
    view->zoomBy(1.2);
    const auto camera = view->cameraState();
    const auto path = session->path();
    const auto directory = desktop_->directory();
    const auto revision = desktop_->sessionRevision();
    const auto mesh = session->meshIndex(), binding = session->bindingIndex();
    const auto restore = qScopeGuard([&] {
      workspace->setProperty("focusMode", false);
      desktop_->preference("inspectorMode", "auto");
      window_->resize(1600, 900);
      desktop_->clearAsset();
    });
    const auto click = [&](const char *name) {
      auto *control = item(name);
      QVERIFY(control && control->isEnabled());
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                        control->mapToScene({control->width()/2, control->height()/2}).toPoint());
    };
    for (const auto width : {1600, 1280}) {
      window_->resize(width, 900);
      QTest::qWait(100);
      if (window_->width() != width) window_->resize(width, 900);
      for (const auto *railName : {"focusFilesRail", "focusInspectorRail"}) {
        click("globalFocusPreview");
        QTRY_VERIFY(workspace->property("focusMode").toBool());
        QTRY_VERIFY(item("focusFilesRail") && item("focusInspectorRail"));
        // Visibility changes precede the RowLayout polish; wait for the
        // requested rail width instead of observing Tool's implicit width.
        QTRY_COMPARE(item("focusFilesRail")->width(), 36.0);
        QTRY_COMPARE(item("focusInspectorRail")->width(), 36.0);
        QVERIFY(item("focusFilesRail")->height() > 600);
        QVERIFY(!item("navigationRail") && !item("inspectorPane"));
        save(QString("focus-rails-%1-%2").arg(width).arg(railName));
        click(railName);
        QTRY_VERIFY(!workspace->property("focusMode").toBool());
        if (QString::fromLatin1(railName) == "focusFilesRail" && width == 1280) {
          auto *drawer = window_->findChild<QObject *>("fileDrawer");
          QVERIFY(drawer);
          QTRY_VERIFY(drawer->property("opened").toBool());
          QMetaObject::invokeMethod(drawer, "close");
          QTRY_VERIFY(!drawer->property("visible").toBool());
        }
        QTRY_VERIFY(item("inspectorPane"));
        QCOMPARE(view->cameraState(), camera);
        QCOMPARE(session->path(), path);
        QCOMPARE(desktop_->directory(), directory);
        QCOMPARE(desktop_->sessionRevision(), revision);
        QCOMPARE(session->meshIndex(), mesh);
        QCOMPARE(session->bindingIndex(), binding);
        save(QString("focus-restored-%1-%2").arg(width).arg(railName));
      }
    }
    desktop_->preference("inspectorMode", "hidden");
    click("globalFocusPreview");
    click("focusInspectorRail");
    QTRY_VERIFY(item("inspectorPane"));
    QCOMPARE(view->cameraState(), camera);
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelDisplayControls() {
    try {
    const QDir fixtures(requireFixture("FORMAVIEW_MODEL_FIXTURES"));
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session && fixtures.exists("external.gltf"));
    desktop_->setLanguage("zh-CN");
    desktop_->openPath(fixtures.filePath("external.gltf"));
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable() &&
        session->path() == fixtures.filePath("external.gltf"),10000);
    QTRY_VERIFY(modelPanelsReady());
    window_->requestActivate();
    QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
    QSignalSpy presented(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!presented.isEmpty());
    auto *view=qobject_cast<ModelView *>(item("modelViewport"));
    QVERIFY(view);
    const auto click=[&](QQuickItem *control) {
      QVERIFY(control && control->isVisible() && control->isEnabled());
      QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,control->mapToScene({control->width()/2,control->height()/2}).toPoint());
    };
    const auto frame=view->frame;
    const auto counts=session->info();
    const auto camera=view->cameraState();
    QVERIFY(!view->gridVisible() && !view->axesVisible());
    click(item("modelGroundGrid")); click(item("modelOriginAxes"));
    QTRY_VERIFY(view->gridVisible() && view->axesVisible());
    click(item("modelGroundGrid"));
    QTRY_VERIFY(!view->gridVisible());
    QVERIFY(view->axesVisible());
    click(item("modelOriginAxes"));
    QTRY_VERIFY(!view->axesVisible());
    QCOMPARE(view->frame,frame);
    QCOMPARE(view->cameraState(),camera);
    QCOMPARE(session->info().value("visibleTriangles"),counts.value("visibleTriangles"));
    save("model-guides-hidden");
    click(item("modelGroundGrid")); click(item("modelOriginAxes"));
    QTRY_VERIFY(view->gridVisible() && view->axesVisible());
    save("model-guides-visible");
    const auto start=view->mapToScene({view->width()/2,view->height()/2}).toPoint();
    const auto yaw=view->cameraState().value("yaw").toDouble();
    QTest::mousePress(window_,Qt::LeftButton,Qt::NoModifier,start);
    QTest::mouseMove(window_,start+QPoint(80,0),30);
    QTest::mouseRelease(window_,Qt::LeftButton,Qt::NoModifier,start+QPoint(80,0));
    QTRY_VERIFY(view->cameraState().value("yaw").toDouble()<yaw);
    const auto rightYaw=view->cameraState().value("yaw").toDouble();
    QTest::mousePress(window_,Qt::LeftButton,Qt::NoModifier,start);
    QTest::mouseMove(window_,start-QPoint(80,0),30);
    QTest::mouseRelease(window_,Qt::LeftButton,Qt::NoModifier,start-QPoint(80,0));
    QTRY_VERIFY(view->cameraState().value("yaw").toDouble()>rightYaw);
    view->fit();
    const auto &vertices=view->frame->vertices;
    QVERIFY(vertices.size()>=3);
    QVector3D centre;
    for (int i=0;i<3;++i) centre+=QVector3D(vertices[i].x,vertices[i].y,vertices[i].z)/3;
    const auto ndc=view->viewMatrix.map(centre);
    const auto hit=view->mapToScene({(ndc.x()+1)*view->width()/2,(1-ndc.y())*view->height()/2});
    QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,hit.toPoint());
    QTRY_VERIFY(!session->picked().isEmpty());
    QVERIFY(item("folderDriveButton") && item("copyFolderPath"));
    QVERIFY(item("editLocation") && item("editLocation")->property("iconName").toString().isEmpty());
    save("model-left-click-source-inspection");
    desktop_->clearAsset();
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void genericResourcesRespectCollapse() {
    const auto restore=qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(fixture_+"/asset0.obj");
    QTRY_VERIFY(idle() && !desktop_->asset().isEmpty());
    auto *model=qobject_cast<ModelSession *>(desktop_->model());
    QTRY_VERIFY(!model->busy() && !model->preparing());
    auto *inspector = item("inspectorPane");
    QVERIFY(inspector);
    const auto previousTab = inspector->property("showInfo");
    const auto restoreTab = qScopeGuard([&] { inspector->setProperty("showInfo", previousTab); });
    inspector->setProperty("showInfo", true);
    QTRY_VERIFY(item("genericResourceSection"));
    auto *section=item("genericResourceSection");
    QVERIFY(desktop_->reportMissingResource(desktop_->sessionRevision(),"review-fold","missing.png"));
    QTRY_VERIFY(section->property("checked").toBool() && item("genericResourceList"));
    const auto point=section->mapToScene({section->width()/2,section->height()/2}).toPoint();
    QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,point);
    QTRY_VERIFY(!section->property("checked").toBool());
    QTRY_VERIFY(!window_->findChild<QQuickItem *>("genericResourceList")->isVisible());
    QCOMPARE(desktop_->resourceIssues().size(),1);
    desktop_->validateResource("review-fold",fixture_+"/still-missing.png");
    QTRY_VERIFY(idle());
    QVERIFY(!section->property("checked").toBool());
    save("review-resources-collapsed-with-report");
    QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,point);
    QTRY_VERIFY(section->property("checked").toBool() && item("genericResourceList"));
  }
  void modelInspectorCollapseRestoresGeometry() {
    try {
    QTest::failOnWarning(QRegularExpression(".*(ReferenceError|TypeError|Binding loop detected).*"));
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore=qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->setLanguage("zh-CN");
    window_->resize(1600,900);
    desktop_->openPath(requireFixture("FORMAVIEW_ANIMATION_TARGET"));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),30000);
    QTRY_VERIFY(modelPanelsReady());
    QSignalSpy panelsFrame(window_,&QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!panelsFrame.isEmpty());
    QTRY_VERIFY(item("modelInspector"));
    item("modelInspector")->setProperty("tab",0);
    QTRY_VERIFY(item("modelNodeMatrices"));
    auto *header=item("modelNodeMatrices");
    auto *details=window_->findChild<QQuickItem *>("modelNodeDetails");
    auto *column=item("modelSceneColumn");
    auto *statistics=item("modelStatistics");
    auto *resources=item("modelSourceResources");
    QVERIFY(header && details && column && statistics && resources);
    QTRY_VERIFY(!header->property("checked").toBool());
    QTRY_VERIFY(!details->isVisible());
    QTest::qWait(80);
    const auto initialHeight=column->height();
    const auto initialStatistics=statistics->y();
    const auto initialResources=resources->y();
    save("inspector-collapse-before");
    for(int cycle=0;cycle<3;++cycle) {
      const auto point=header->mapToScene({header->width()/2,header->height()/2}).toPoint();
      QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,point);
      QTRY_VERIFY(header->property("checked").toBool() && details->isVisible());
      QTRY_VERIFY(column->height()>initialHeight+100);
      if(cycle==0) save("inspector-collapse-expanded");
      QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,point);
      QTRY_VERIFY(!header->property("checked").toBool() && !details->isVisible());
      QTRY_VERIFY(std::abs(column->height()-initialHeight)<1);
      QTRY_VERIFY(std::abs(statistics->y()-initialStatistics)<1);
      QTRY_VERIFY(std::abs(resources->y()-initialResources)<1);
    }
    save("inspector-collapse-after");
    session->setMode(3);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QTRY_VERIFY(window_->findChild<QQuickItem *>("modelLodDetails")->isVisible());
    session->setMode(0);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QTRY_VERIFY(!window_->findChild<QQuickItem *>("modelLodDetails")->isVisible());
    QTRY_VERIFY(std::abs(column->height()-initialHeight)<1);
    desktop_->clearAsset();
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelSkeletonNavigation() {
    try {
    QTest::failOnWarning(QRegularExpression(".*(ReferenceError|TypeError|Binding loop detected|Unable to assign).*"));
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    window_->resize(1600,900);
    desktop_->openPath(requireFixture("FORMAVIEW_ANIMATION_TARGET"));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),30000);
    QTRY_VERIFY(modelPanelsReady());
    QSignalSpy panelsFrame(window_,&QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!panelsFrame.isEmpty());
    QTRY_VERIFY(item("modelInspectorTab1"));
    const auto click=[&](QQuickItem *control) {
      QVERIFY(control && control->isVisible() && control->isEnabled());
      QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,control->mapToScene({control->width()/2,control->height()/2}).toPoint());
    };
    click(item("modelInspectorTab1"));
    QTRY_VERIFY(item("modelBoneTree") && item("modelBoneSearch"));
    auto *tree=item("modelBoneTree"); auto *search=item("modelBoneSearch");
    QVERIFY(tree && search && tree->isVisible());
    QVERIFY(!item("modelBindingMatrices")->property("checked").toBool());
    QVERIFY(session->skeleton()->rowCount()>0);
    auto *view=qobject_cast<ModelView *>(item("modelViewport"));
    QVERIFY(view);
    view->orbit(17,8); view->zoomBy(1.2);
    const auto camera=view->cameraState();
    const auto shoulder=session->skeleton()->match(session->skeleton()->index(0,0),Qt::DisplayRole,"L_Shoulder_a",1,Qt::MatchRecursive | Qt::MatchExactly);
    QVERIFY(!shoulder.isEmpty());
    session->selectSkeletonIndex(session->skeleton()->indexForNode(shoulder.front().data(ModelSkeleton::NodeKey).toString(),shoulder.front().data(ModelSkeleton::JointIndex).toInt()));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QTest::qWait(100);
    const auto selection=session->skeletonSelection();
    QVERIFY(selection.value("inPalette").toBool());
    QVERIFY(session->frame()->selectionVertices>0);
    QCOMPARE(view->cameraState(),camera);
    const auto shot=captureWindow(window_);
    const auto viewTop=view->mapToScene({0,0})*window_->devicePixelRatio();
    const QRect viewPixels(viewTop.toPoint(),QSize(int(view->width()*window_->devicePixelRatio()),int(view->height()*window_->devicePixelRatio())));
    int orangePixels=0;
    for(int y=viewPixels.top();y<=viewPixels.bottom();++y) for(int x=viewPixels.left();x<=viewPixels.right();++x) {
      const auto colour=shot.pixelColor(x,y);
      if(colour.red()>200 && colour.green()>80 && colour.green()<180 && colour.blue()>20 && colour.blue()<100) ++orangePixels;
    }
    QVERIFY2(orangePixels>5,"Selected source binding segment must actually appear in the real model viewport");
    evidence_["skeleton_selection_orange_pixels"]=orangePixels;
    save("skeleton-real-cloud-selected");
    QQuickItem *candidate=nullptr;
    const auto findRow=[&](auto &&self,QQuickItem *parent)->void {
      for(auto *child:parent->childItems()) {
        const auto key=child->property("nodeKey").toString();
        const auto point=child->mapToItem(tree,{child->width()/2,child->height()/2});
        if (!candidate && child->isVisible() && child->property("jointIndex").isValid() && child->property("jointIndex").toInt()>=0 && key!=selection.value("id").toString() && QRectF(0,0,tree->width(),tree->height()).contains(point)) candidate=child;
        self(self,child);
      }
    };
    findRow(findRow,tree); QVERIFY(candidate);
    const auto clickedId=candidate->property("nodeKey").toString();
    click(candidate);
    QTRY_COMPARE(session->skeletonSelection().value("id").toString(),clickedId);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QCOMPARE(view->cameraState(),camera);
    session->selectSkeletonIndex(session->skeleton()->indexForNode(selection.value("id").toString(),selection.value("boneIndex").toInt()));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QVERIFY(QMetaObject::invokeMethod(tree,"reveal",Q_ARG(bool,false)));
    session->skeleton()->setSearchText("not_a_real_bone");
    QCoreApplication::processEvents();
    QCOMPARE(session->skeleton()->rowCount(),0);
    session->skeleton()->setSearchText("");
    QTRY_VERIFY(session->skeleton()->rowCount()>0);
    search->forceActiveFocus(); QInputMethodEvent query; query.setCommitString("not_a_real_bone"); QCoreApplication::sendEvent(search,&query);
    QTRY_COMPARE(session->skeleton()->rowCount(),0);
    QCOMPARE(session->skeletonSelection(),selection);
    click(item("modelBoneLocate"));
    QTRY_VERIFY(session->skeleton()->rowCount()>0);
    QCOMPARE(search->property("text").toString(),QString{});
    click(item("modelBoneHeat"));
    QTRY_VERIFY_WITH_TIMEOUT(session->mode()==2 && session->inspectable(),10000);
    QCOMPARE(session->skeletonSelection(),selection);
    click(item("modelBindingMatrices"));
    QTRY_VERIFY(!visualItems(window_->contentItem(),"modelMatrixValues").isEmpty());
    save("skeleton-real-cloud-advanced");
    click(item("modelBoneCollapse"));
    QTest::qWait(80);
    save("skeleton-real-cloud-collapsed");
    // Cloud's implicit FBX root is intentionally omitted. Exercise the
    // non-palette ancestor contract with a real explicit auxiliary root.
    const auto ancestorFixture = requireFixture("FORMAVIEW_MODEL_FIXTURES") + "/eight-normalized.gltf";
    desktop_->openPath(ancestorFixture);
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable() &&
        session->path() == ancestorFixture,30000);
    QTRY_VERIFY(modelPanelsReady());
    panelsFrame.clear();
    window_->update();
    QTRY_VERIFY(!panelsFrame.isEmpty());
    click(item("modelInspectorTab1"));
    QTRY_VERIFY(item("modelBindingMatrices"));
    session->selectSkeletonIndex(session->skeleton()->indexForNode({}, 0));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    const auto fixtureSelection = session->skeletonSelection();
    QVERIFY(fixtureSelection.value("inPalette").toBool());
    if (!item("modelBindingMatrices")->property("checked").toBool())
      click(item("modelBindingMatrices"));
    QTRY_VERIFY(!visualItems(window_->contentItem(),"modelMatrixValues").isEmpty());
    auto *bindingDetails=window_->findChild<QQuickItem *>("modelBindingDetailsLoader");
    auto *sourceDetails=window_->findChild<QQuickItem *>("modelSourceDetailsLoader");
    QVERIFY(bindingDetails && sourceDetails && bindingDetails->isVisible());
    QTRY_VERIFY(sourceDetails->y()>100);
    const auto ancestor=session->skeleton()->index(0,0);
    QVERIFY(ancestor.isValid() && ancestor.data(ModelSkeleton::JointIndex).toInt()<0);
    session->selectSkeletonIndex(ancestor);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QTRY_VERIFY(!bindingDetails->isVisible());
    QTRY_VERIFY(std::abs(sourceDetails->y())<1);
    QVERIFY(!item("modelBoneHeat")->isEnabled());
    save("review-skeleton-ancestor-without-binding-gap");
    session->selectSkeletonIndex(session->skeleton()->indexForNode(fixtureSelection.value("id").toString(),fixtureSelection.value("boneIndex").toInt()));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QTRY_VERIFY(bindingDetails->isVisible() && sourceDetails->y()>100);
    desktop_->clearAsset();
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelProfessionalUi() {
    try {
    QTest::failOnWarning(QRegularExpression(".*(Binding loop detected|invalid context|Qt.callLater).*"));
    const QDir fixtures(requireFixture("FORMAVIEW_MODEL_FIXTURES"));
    QVERIFY2(fixtures.exists("external.gltf"), "Set FORMAVIEW_MODEL_FIXTURES to the generated M06 fixtures");
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    auto *workspace = item("workspace");
    QVERIFY(session && workspace);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("focusMode", false);
    desktop_->preference("fileWidth", 236);
    desktop_->preference("filesVisible", true);
    desktop_->preference("inspectorMode", "auto");
    const auto restore = qScopeGuard([&] {
      workspace->setProperty("focusMode", false);
      window_->resize(1600, 900);
      desktop_->setLanguage("zh-CN");
      desktop_->clearAsset();
    });
    const auto click = [&](QQuickItem *control) {
      QVERIFY(control && control->isVisible() && control->isEnabled());
      const auto point = control->mapToScene({control->width()/2, control->height()/2});
      QVERIFY(QRectF(0, 0, window_->width(), window_->height()).contains(point));
      QSignalSpy clicked(control,SIGNAL(clicked()));
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, point.toPoint());
      QCOMPARE(clicked.count(),1);
    };
    const auto ready = [&] { return !session->busy() && session->inspectable(); };
    desktop_->openPath(fixtures.filePath("external.gltf"));
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == fixtures.filePath("external.gltf") && ready(), 10000);
    QTRY_VERIFY(item("modelPane") && item("modelInspector"));
    const auto originalMesh = session->meshIndex();
    const auto originalBinding = session->bindingIndex();
    QJsonArray screens;
    for (const auto &layout : {QString("default"), QString("focus"), QString("narrow")}) {
      const auto size = layout == "narrow" ? QSize(1280,800) : QSize(1600,900);
      window_->resize(size);
      // Expanded client-area margins settle after the first native resize
      // at fractional DPI. Compare the actual client size after that update.
      QTest::qWait(100);
      if (window_->size() != size) {
        window_->resize(size);
        QTest::qWait(100);
      }
      QCOMPARE(window_->size(), size);
      workspace->setProperty("focusMode", layout == "focus");
      QTest::qWait(80);
      for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
        desktop_->setLanguage(language);
        QTest::qWait(100);
        for (int mode = 0; mode < 4; ++mode) {
          const auto name = QByteArray("modelModeTab") + QByteArray::number(mode);
          click(item(name.constData()));
          QTRY_COMPARE(session->mode(), mode);
          QTRY_VERIFY_WITH_TIMEOUT(ready(), 10000);
          QTest::qWait(80);
          QCOMPARE(session->meshIndex(), originalMesh);
          QCOMPARE(session->bindingIndex(), originalBinding);
          QCOMPARE(item("modelPane")->property("narrow").toBool(), layout == "narrow");
          if (mode == 1) {
            QVERIFY(item("uvViewport"));
            QCOMPARE(bool(item("modelViewport")), layout != "narrow");
          }
          const auto screenshot = QString("professional-%1-%2-mode%3").arg(layout,language).arg(mode);
          save(screenshot);
          screens.append(QJsonObject{{"name",screenshot},{"layout",layout},{"language",language},
                                     {"mode",mode},{"width",window_->width()},{"height",window_->height()},
                                     {"dpr",window_->devicePixelRatio()}});
        }
      }
    }
    workspace->setProperty("focusMode", false);
    window_->resize(1600,900);
    desktop_->setLanguage("zh-CN");
    QTest::qWait(100);
    click(item("modelModeTab1"));
    QTRY_VERIFY_WITH_TIMEOUT(ready() && session->mode() == 1, 10000);
    QVERIFY(!session->uvBackground().value("shown").toBool());
    save("professional-uv0-outside-reference");
    auto *uvChoice = item("modelUVChoice");
    QVERIFY(uvChoice);
    uvChoice->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Down);
    QTRY_VERIFY_WITH_TIMEOUT(session->uvIndex() == 1 && ready(), 10000);
    QVERIFY(session->uvBackground().value("shown").toBool());
    QCOMPARE(session->frameFor(true)->backgroundVertices, 6U);
    QVERIFY(item("modelUVBackgroundLegend")->property("text").toString().contains("TEXCOORD_1"));
    auto *uvView = qobject_cast<ModelView *>(item("uvViewport"));
    QVERIFY(uvView);
    uvView->panBy(35, -20);
    uvView->zoomBy(1.25);
    const auto manualCamera = uvView->cameraState();
    QVERIFY(!manualCamera.value("automatic").toBool());
    click(item("modelUVMaterialOnly"));
    QTRY_VERIFY_WITH_TIMEOUT(session->materialOnly() && ready(), 10000);
    QCOMPARE(uvView->cameraState(), manualCamera);
    save("professional-uv1-rgb-background");
    desktop_->openPath(fixtures.filePath("two-materials.obj"));
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == fixtures.filePath("two-materials.obj") && ready(), 10000);
    click(item("modelModeTab1"));
    QTRY_VERIFY_WITH_TIMEOUT(session->mode() == 1 && ready(), 10000);
    auto *materialChoice = item("modelUVMaterialChoice");
    QVERIFY(materialChoice);
    materialChoice->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_End);
    QTRY_VERIFY_WITH_TIMEOUT(session->materialIndex() == session->materials().size() - 1 && ready(), 10000);
    click(item("modelUVMaterialOnly"));
    QTRY_VERIFY_WITH_TIMEOUT(session->materialOnly() && ready(), 10000);
    QCOMPARE(session->info().value("visibleTriangles").toInt(), 1);
    QCOMPARE(session->frameFor(true)->sourceTriangles, 1ULL);
    save("professional-uv-material-range");
    window_->resize(1280,800);
    QTest::qWait(100);
    if (window_->size() != QSize(1280,800)) window_->resize(1280,800);
    QTRY_COMPARE(window_->size(), QSize(1280,800));
    QTRY_VERIFY(item("modelPane")->property("narrow").toBool());
    QVERIFY(item("modelUVMaterialChoice")->isVisible());
    QVERIFY(item("modelUVMaterialOnly")->isVisible());
    save("professional-uv-material-narrow");
    window_->resize(1600,900);
    QTest::qWait(100);
    desktop_->openPath(fixtures.filePath("eight-normalized.gltf"));
    QTRY_VERIFY_WITH_TIMEOUT(session->path()==fixtures.filePath("eight-normalized.gltf") && ready(),10000);
    click(item("modelModeTab2"));
    QTRY_VERIFY_WITH_TIMEOUT(ready() && session->mode()==2,10000);
    session->pick(QMatrix4x4{},QPointF(-.6,-.6));
    QCOMPARE(session->influences().size(),8);
    click(item("modelPointToggle"));
    QTRY_VERIFY(item("modelAllInfluences"));
    QTRY_COMPARE(item("modelAllInfluences")->property("count").toInt(),8);
    auto *influences = item("modelAllInfluences");
    QTRY_VERIFY(influences->height()>=100);
    QTRY_VERIFY(influences->property("contentHeight").toDouble()>influences->height());
    QTest::qWait(100);
    const auto scrollPoint = influences->mapToScene({influences->width()/2,influences->height()/2});
    QWheelEvent scroll(scrollPoint,window_->mapToGlobal(scrollPoint.toPoint()),{},QPoint(0,-960),Qt::NoButton,Qt::NoModifier,Qt::NoScrollPhase,false);
    QCoreApplication::sendEvent(window_,&scroll);
    QTRY_VERIFY(influences->property("contentY").toDouble()>0);
    QTRY_VERIFY(item("modelInfluenceRow7"));
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
      auto *lastRow=item("modelInfluenceRow7");
      if (!lastRow) return false;
      const auto position=lastRow->mapToItem(influences,{0,0});
      return position.y()>=-1 && position.y()+lastRow->height()<=influences->height()+1;
    })(),3000);
    QTest::qWait(60);
    save("professional-all-eight-last-record");
    click(item("modelInspectorTab1"));
    click(item("modelBindingMatrices"));
    QTRY_VERIFY(!visualItems(window_->contentItem(),"modelMatrixValues").isEmpty());
    for (auto *values : visualItems(window_->contentItem(),"modelMatrixValues")) {
      QVERIFY(values->property("readOnly").toBool());
      QCOMPARE(values->property("text").toString().count('\n'),3);
    }
    save("professional-binding-matrices");
    click(item("modelInspectorTab0"));
    click(item("modelNodeMatrices"));
    QTRY_VERIFY(!visualItems(window_->contentItem(),"modelMatrixValues").isEmpty());
    save("professional-node-matrices");
    click(item("modelModeTab1"));
    QTRY_VERIFY_WITH_TIMEOUT(ready() && session->mode()==1,10000);
    QVERIFY(session->uvSets().isEmpty());
    QVERIFY(!session->frameFor(true) || session->frameFor(true)->vertices.empty());
    save("professional-no-uv-source");
    evidence_["professional_ui"] = screens;
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelGltfLodPreview() {
#ifdef FORMAVIEW_MODEL_UI
    const auto path = requireFixture("FORMAVIEW_GLTF_LOD_SAMPLE", true);
    if (path.isEmpty()) QSKIP("Requires the prototype LOD_Collision_Study.gltf");
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(path);
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == path && session->inspectable() && modelPanelsReady(), 30000);
    QCOMPARE(session->meshes().size(), 5);
    QCOMPARE(session->lodGroups(), QStringList{"Body_LOD0 [node/0]"});
    const auto levels = session->lodLevels();
    QCOMPARE(levels.size(), 3);
    QTRY_COMPARE(session->info().value("visibleTriangles").toInt(), 1068);
    auto *lodTab = item("modelModeTab3");
    QVERIFY(lodTab);
    QSignalSpy presented(window_, &QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!presented.isEmpty());
    QTest::mouseClick(window_, Qt::LeftButton, {}, lodTab->mapToScene(lodTab->boundingRect().center()).toPoint());
    QTRY_VERIFY(item("modelLodLevel2"));
    for (int level = 0; level < levels.size(); ++level) {
      const int triangles[] = {960, 224, 48};
      QCOMPARE(levels[level].toMap().value("meshes").toInt(), 1);
      QCOMPARE(levels[level].toMap().value("triangles").toInt(), triangles[level]);
      auto *button = item(qPrintable(QString("modelLodLevel%1").arg(level)));
      QVERIFY(button && button->isEnabled());
      QTest::mouseClick(window_, Qt::LeftButton, {}, button->mapToScene(button->boundingRect().center()).toPoint());
      QTRY_COMPARE(session->info().value("visibleTriangles").toInt(), triangles[level] + 108);
    }
    session->selectMesh(0);
    QTRY_VERIFY(session->inspectable() && session->classification().value("hiddenByLevel").toBool());
    auto *action = item("modelLodMeshAction");
    QVERIFY(action);
    QTest::mouseClick(window_, Qt::LeftButton, {}, action->mapToScene(action->boundingRect().center()).toPoint());
    QTRY_COMPARE(session->info().value("visibleTriangles").toInt(), 1068);
    QCOMPARE(session->meshIndex(), 0);
    QCOMPARE(session->collisionMode(), 0);
    QCOMPARE(session->lodSummary().value("surface").toInt(), 1068);
    QCOMPARE(session->lodSummary().value("collision").toInt(), 0);
    session->selectMesh(3);
    QVERIFY(!session->classification().value("collision").toBool());
    QVERIFY(!session->classification().value("candidate").toString().isEmpty());
    session->classifyMesh({}, 0, true);
    session->setCollisionMode(1);
    QTRY_VERIFY(session->inspectable());
    QTRY_COMPARE(session->lodSummary().value("surface").toInt(), 1056);
    QCOMPARE(session->lodSummary().value("collision").toInt(), 12);
    const auto &vertices = session->frame()->vertices;
    QCOMPARE(std::count_if(vertices.begin(), vertices.end(), [](const auto &v) {
      return v.alphaMode == -3.F && v.r + v.g + v.b == 1.F;
    }), 36);
    save("prototype-lod-preview");
    session->selectMesh(3);
    session->classifyMesh(session->lodGroups().first(), 3, true);
    session->requestLod(3);
    QTRY_VERIFY(session->inspectable());
    const auto collisionLevel = session->lodLevels().last().toMap();
    QCOMPARE(collisionLevel.value("collisionMeshes").toInt(), 1);
    QCOMPARE(collisionLevel.value("collisionTriangles").toInt(), 12);
    QVERIFY(collisionLevel.value("current").toBool());
    QCOMPARE(session->lodSummary().value("surface").toInt(), 96);
    QCOMPARE(session->lodSummary().value("collision").toInt(), 12);

    // A branch inherits its parent's membership, while conflicting references
    // must not make the same mesh disappear under an arbitrary LOD filter.
    QFile sample(path);
    QVERIFY(sample.open(QIODevice::ReadOnly));
    auto gltf = QJsonDocument::fromJson(sample.readAll()).object();
    auto nodes = gltf.value("nodes").toArray();
    auto high = nodes[0].toObject();
    high["children"] = QJsonArray{4};
    nodes[0] = high;
    gltf["scenes"] = QJsonArray{QJsonObject{{"nodes", QJsonArray{0, 1, 2, 3}}}};
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto variant = temp.filePath("membership.gltf");
    for (const bool conflicting : {false, true}) {
      if (conflicting) {
        auto other = nodes[3].toObject();
        other["extensions"] = QJsonObject{{"MSFT_lod", QJsonObject{{"ids", QJsonArray{4}}}}};
        nodes[3] = other;
      }
      gltf["nodes"] = nodes;
      QFile file(variant);
      QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
      const auto json = QJsonDocument(gltf).toJson();
      QCOMPARE(file.write(json), json.size());
      file.close();
      const auto doc = readModelDocument(variant, {});
      const auto &child = doc->meshes.at(4);
      QCOMPARE(child.classification.group.isEmpty(), conflicting);
      if (!conflicting) QCOMPARE(child.classification.group, doc->meshes[0].classification.group);
    }
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelLodNativeFlow() {
    try {
    QTest::failOnWarning(QRegularExpression(".*(ReferenceError|TypeError|Binding loop detected|invalid context).*"));
    desktop_->setLanguage("zh-CN");
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto cleanup=qScopeGuard([&]{desktop_->clearAsset();});
    const QString path=requireFixture("FORMAVIEW_LOD_SAMPLE");
    desktop_->openPath(path);
    QTRY_COMPARE_WITH_TIMEOUT(session->path(),path,10000);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),30000);
    QTRY_VERIFY(modelPanelsReady());
    QSignalSpy panelsFrame(window_,&QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!panelsFrame.isEmpty());
    QVERIFY(session->lodGroups().size()==2 && session->lodLevels().size()==3);
    const auto ensureVisible=[&](QQuickItem *control) {
      QTRY_VERIFY(control->width()>0 && control->height()>0);
      if(auto *scroll=item("modelSceneScroll");scroll && scroll->isAncestorOf(control)) {
        const auto point=control->mapToItem(scroll,{control->width()/2,control->height()/2});
        if(point.y()<0 || point.y()>scroll->height()) {
          auto *flick=scroll->property("contentItem").value<QQuickItem *>();
          QVERIFY(flick);
          flick->setProperty("contentY",flick->property("contentY").toDouble()+point.y()-scroll->height()/2);
          QTest::qWait(50);
        }
      }
    };
    const auto click=[&](const char *name) {
      auto *control=item(name);
      QVERIFY2(control && control->isEnabled(),name);
      ensureVisible(control);
      QSignalSpy clicked(control,SIGNAL(clicked()));
      QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,control->mapToScene({control->width()/2,control->height()/2}).toPoint());
      QCOMPARE(clicked.count(),1);
    };
    click("modelModeTab3");
    QTRY_VERIFY(item("modelLodLevel2"));
    const auto sourceClassification = session->classification();
    for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
      desktop_->setLanguage(language);
      click("modelClassifyMesh"); QTRY_VERIFY(item("modelClassificationGroup"));
      save("lod-classification-theme-" + language);
      window_->requestActivate(); QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
      QTest::keyClick(window_, Qt::Key_Escape); QTRY_VERIFY(!item("modelClassificationGroup"));
      QCOMPARE(session->classification(), sourceClassification);
    }
    desktop_->setLanguage("zh-CN");
    click("modelLodLevel2");
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && session->lodLevels()[2].toMap().value("current").toBool(),10000);
    const auto levelFrame=session->frame();
    save("lod-native-level2");
    click("modelModeTab1");
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QVERIFY(session->frame()->lines);
    QVERIFY(session->lodLevels()[2].toMap().value("current").toBool());
    click("modelModeTab3");
    QTRY_VERIFY(item("modelCollisionChoice"));
    auto *choice=item("modelCollisionChoice");
    ensureVisible(choice);
    QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,choice->mapToScene({choice->width()/2,choice->height()/2}).toPoint());
    QTest::keyClick(window_,Qt::Key_End);
    QTest::keyClick(window_,Qt::Key_Return);
    QTRY_COMPARE(session->collisionMode(),2);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    const auto hasDrawnGeometry = [&] {
      const auto frame=session->frame();
      return frame->geometry ? std::any_of(frame->draws.begin(),frame->draws.end(),
          [](const auto &draw) { return draw.count > 0; }) : !frame->vertices.empty();
    };
    QVERIFY(!hasDrawnGeometry()); // No source collision: never invent PhysicsAsset.
    save("lod-native-no-exported-collision");
    session->setCollisionMode(0);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    click("modelLodLevel0");
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && session->lodLevels()[0].toMap().value("current").toBool(),10000);
    QVERIFY(session->frame()!=levelFrame);
    QVERIFY(hasDrawnGeometry());
    evidence_["lod_native_flow"]=QJsonObject{{"source",path},{"info",QJsonObject::fromVariantMap(session->info())},{"levels",QJsonArray::fromVariantList(session->lodLevels())},{"boundary","Actual QML buttons/ComboBox driven by Qt window mouse/key events; not OS input latency."}};
    desktop_->clearAsset();
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelWeightHeatToggle() {
    try {
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto path=QDir::fromNativeSeparators(requireFixture("FORMAVIEW_HEAT_FIXTURE"));
    QVERIFY2(QFileInfo::exists(path), "Set FORMAVIEW_HEAT_FIXTURE to a synthetic skinned FBX");
    const auto cleanup=qScopeGuard([&]{desktop_->clearAsset();});
    desktop_->setLanguage("zh-CN");
    const auto payload=[&] {
      const auto frame=session->frame();
      return frame && frame->geometry ? frame->geometry : frame;
    };
    const auto click=[&](const char *name) {
      QSignalSpy presented(window_, &QQuickWindow::frameSwapped);
      window_->update(); QTRY_VERIFY(!presented.isEmpty());
      auto *control=item(name);
      QVERIFY(control && control->isVisible() && control->isEnabled());
      QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,
                       control->mapToScene({control->width()/2,control->height()/2}).toPoint());
    };
    const auto open=[&](const QString &source) {
      desktop_->openPath(source);
      QTRY_COMPARE_WITH_TIMEOUT(session->path(),source,10000);
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && modelPanelsReady(),10000);
    };
    open(path);
    click("modelInspectorTab1");
    QVERIFY(session->skeletonSelection().value("inPalette").toBool());
    const auto normal=payload();
    QVERIFY(normal && !normal->heat && normal->lit);
    for (int i=0;i<2;++i) {
      click("modelBoneHeat");
      QTRY_VERIFY(session->inspectable() && payload()->heat);
      QCOMPARE(session->mode(),2);
      click("modelBoneHeat");
      QTRY_COMPARE(session->mode(),0);
      QTRY_VERIFY(session->inspectable() && !payload()->heat && payload()->lit);
      QVERIFY(!item("modelBoneHeat")->property("checked").toBool());
      QCOMPARE(payload()->vertices.size(),normal->vertices.size());
      QCOMPARE(payload()->rgba,normal->rgba);
      for (std::size_t v=0;v<normal->vertices.size();++v) {
        const auto &before=normal->vertices[v], &after=payload()->vertices[v];
        QCOMPARE(after.r,before.r); QCOMPARE(after.g,before.g); QCOMPARE(after.b,before.b);
        QCOMPARE(after.alpha,before.alpha);
      }
    }
    for (const auto *target : {"modelInspectorTab0", "modelInspectorTab2", "modelModeTab0", "modelModeTab1"}) {
      click("modelInspectorTab1");
      click("modelBoneHeat");
      QTRY_VERIFY(session->inspectable() && payload()->heat);
      QVERIFY(item("modelBoneHeat")->property("checked").toBool());
      QCOMPARE(item("modelBoneHeat")->property("text").toString(),QString("关闭权重热力"));
      click(target);
      QTRY_VERIFY(session->mode()!=2 && session->inspectable() && !payload()->heat);
    }
    click("modelInspectorTab1"); click("modelBoneHeat");
    QTRY_COMPARE(session->mode(),2);
    desktop_->clearAsset();
    QCOMPARE(session->mode(),0);
    QVERIFY(!session->frame());
    open(path);
    QCOMPARE(session->mode(),0);
    click("modelInspectorTab1"); click("modelBoneHeat");
    QTRY_VERIFY(session->inspectable() && payload()->heat);
    const auto unweighted=root_+"/无权重.obj";
    QFile obj(unweighted); QVERIFY(obj.open(QIODevice::WriteOnly));
    obj.write("v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n"); obj.close();
    open(unweighted);
    QCOMPARE(session->mode(),0);
    QVERIFY(!payload()->heat);
    click("modelInspectorTab1");
    QVERIFY(!item("modelBoneHeat")->isEnabled());
    QVERIFY(item("modelBoneHeatFeedback"));
    click("modelModeTab2");
    QTRY_COMPARE(session->mode(),2);
    QVERIFY(item("modelBoneHeat")->isEnabled());
    click("modelBoneHeat");
    QTRY_VERIFY(session->mode()==0 && session->inspectable() && !payload()->heat);
    save("weight-heat-exited-unweighted");
    open(path);
    click("modelInspectorTab1"); click("modelBoneHeat");
    QTRY_VERIFY(session->inspectable() && payload()->heat);
    session->open(root_+"/missing-model.fbx");
    QTRY_VERIFY(!session->busy());
    QCOMPARE(session->mode(),0);
    QVERIFY(!session->error().isEmpty());
    open(path);
    QVERIFY(!payload()->heat);
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelMultipleBindingsNativeFlow() {
    try {
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto path=QDir::fromNativeSeparators(requireFixture("FORMAVIEW_MULTIBINDING_FIXTURE"));
    if(path.isEmpty()) QSKIP("Optional two-binding FBX fixture was not configured");
    QVERIFY2(QFileInfo::exists(path),"Set FORMAVIEW_MULTIBINDING_FIXTURE to the independently generated two-skin FBX fixture");
    const auto cleanup=qScopeGuard([&]{desktop_->clearAsset();});
    desktop_->openPath(path);
    QTRY_COMPARE_WITH_TIMEOUT(session->path(),path,10000);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),30000);
    QTRY_VERIFY(modelPanelsReady());
    QSignalSpy panelsFrame(window_,&QQuickWindow::frameSwapped);
    window_->update();
    QTRY_VERIFY(!panelsFrame.isEmpty());
    QCOMPARE(session->bindings().size(),2);
    QCOMPARE(session->bindingIndex(),-1);
    auto *tab=item("modelInspectorTab1");
    QVERIFY(tab);
    QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,tab->mapToScene({tab->width()/2,tab->height()/2}).toPoint());
    QTRY_VERIFY(item("modelSkinBindingChoice"));
    const auto choose=[&](Qt::Key key) {
      auto *choice=item("modelSkinBindingChoice");
      QVERIFY(choice);
      QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,choice->mapToScene({choice->width()/2,choice->height()/2}).toPoint());
      QTest::keyClick(window_,key); QTest::keyClick(window_,Qt::Key_Return);
    };
    choose(Qt::Key_Home);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && session->bindingIndex()==0,10000);
    const auto firstId=session->bindingInfo().value("id").toString();
    const auto firstFrame=session->frame();
    QVERIFY(!firstId.isEmpty());
    choose(Qt::Key_End);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && session->bindingIndex()==1,10000);
    QVERIFY(session->bindingInfo().value("id").toString()!=firstId);
    QVERIFY(session->frame()!=firstFrame);
    QCOMPARE(session->bones().size(),2);
    save("two-bindings-second-skin");
    session->setMode(2);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    QCOMPARE(session->mode(),2);
    const auto heatPayload=[&] {
      const auto frame=session->frame();
      return frame && frame->geometry ? frame->geometry : frame;
    };
    // GPU poses reference immutable geometry; heat/weights live in that payload.
    QTRY_VERIFY_WITH_TIMEOUT(heatPayload() && heatPayload()->heat,10000);
    const auto secondHeat=heatPayload();
    choose(Qt::Key_Home);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && session->bindingIndex()==0,10000);
    QTRY_VERIFY_WITH_TIMEOUT(heatPayload() && heatPayload()->heat && heatPayload()!=secondHeat,10000);
    QCOMPARE(heatPayload()->vertices.size(),secondHeat->vertices.size());
    QVERIFY(!secondHeat->vertices.empty());
    QVERIFY(std::abs(heatPayload()->vertices[0].weight-secondHeat->vertices[0].weight)>.5F);
    evidence_["multiple_bindings_native"]=QJsonObject{{"source",path},{"first_id",firstId},{"skin_count",2},{"boundary","Actual Qt QML ComboBox selection and heat frames; fixture is an explicitly hand-modified FBX, not claimed as a DCC export."}};
    desktop_->clearAsset();
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelMixedQueuePerformance() {
    try {
#ifdef FORMAVIEW_IMAGE_UI
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    auto *service=qobject_cast<ImageJobs *>(desktop_->imageJobs());
    QVERIFY(session && service);
    const auto path=QDir::fromNativeSeparators(requireFixture("FORMAVIEW_PERFORMANCE_MODEL"));
    if(path.isEmpty()) QSKIP("Optional typical performance fixture was not configured");
    QVERIFY2(QFileInfo::exists(path),"Set FORMAVIEW_PERFORMANCE_MODEL to the 216k-triangle / 256-joint fixture");
    desktop_->openPath(path);
    QTRY_COMPARE_WITH_TIMEOUT(session->path(),path,10000);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),30000);
    QTRY_VERIFY(window_->findChild<ModelView *>("modelViewport"));
    auto *view=window_->findChild<ModelView *>("modelViewport");
    QImage image(1024,1024,QImage::Format_RGB32);
    quint32 random=0x4d3036;
    for(int y=0;y<image.height();++y) {
      auto *row=reinterpret_cast<QRgb *>(image.scanLine(y));
      for(int x=0;x<image.width();++x) {random=random*1664525U+1013904223U;row[x]=0xff000000U|(random&0xffffffU);}
    }
    const auto input=small_+"/model-mixed.bmp",output=root_+"/model-mixed-output";
    QVERIFY(image.save(input)); QVERIFY(QDir().mkpath(output));
    const QVariantMap scope{{"input_roots",QVariantList{small_}},{"output_roots",QVariantList{output}},{"allow_overwrite",false}};
    QStringList inputs; for(int i=0;i<8;++i) inputs.append(input);
    service->preflight(inputs,scope,{{"target","png"},{"png_compression",9}},"model-mixed-{index}.{ext}","skip");
    QTRY_VERIFY_WITH_TIMEOUT(!service->busy() && !service->plan().value("state").toString().isEmpty() && service->plan().value("state")!="planning",30000);
    QVERIFY2(service->plan().value("state")=="ready",qPrintable(QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(service->plan())).toJson())));
    struct Signals {std::atomic<quint64> command{},synced{},swapped{};std::atomic<qint64> swapNs{};};
    const auto telemetrySignals=std::make_shared<Signals>();
    const auto sync=connect(window_,&QQuickWindow::afterSynchronizing,window_,[telemetrySignals]{telemetrySignals->synced.store(telemetrySignals->command.load());},Qt::DirectConnection);
    const auto swap=connect(window_,&QQuickWindow::frameSwapped,window_,[telemetrySignals]{telemetrySignals->swapNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());telemetrySignals->swapped.store(telemetrySignals->synced.load());},Qt::DirectConnection);
    const auto disconnectAll=qScopeGuard([&]{disconnect(sync);disconnect(swap);});
    auto *measured=static_cast<MeasuredApplication *>(QCoreApplication::instance());
    measured->events=0;measured->maxEventMs=0;measured->over100ms=0;measured->slowEvents={};measured->measure=true;
    const auto stop=qScopeGuard([&]{measured->measure=false;});
    service->submit(true); // Explicitly acknowledge this synthetic workload's reported conversion losses.
    int concurrent=0;std::vector<double> samples;
    for(quint64 command=1;command<=240;++command) {
      const auto state=service->job().value("state").toString();
      if(state=="running" || state=="queued") ++concurrent;
      const auto started=std::chrono::steady_clock::now();
      telemetrySignals->command.store(command);view->orbit(command%2?-.5:.5,.1);
      QEventLoop loop;QTimer poll,deadline;poll.setInterval(1);deadline.setSingleShot(true);
      connect(&poll,&QTimer::timeout,&loop,[&]{if(telemetrySignals->swapped.load()>=command)loop.quit();});
      connect(&deadline,&QTimer::timeout,&loop,&QEventLoop::quit);
      poll.start();deadline.start(3000);loop.exec();
      QVERIFY(telemetrySignals->swapped.load()>=command);
      const auto startNs=std::chrono::duration_cast<std::chrono::nanoseconds>(started.time_since_epoch()).count();
      samples.push_back(double(telemetrySignals->swapNs.load()-startNs)/1e6);
    }
    QTRY_COMPARE_WITH_TIMEOUT(service->job().value("state").toString(),QString("succeeded"),30000);
    QJsonArray rawSamples;for(const auto value:samples)rawSamples.append(value);
    std::sort(samples.begin(),samples.end());
    const auto p95=samples[227],p99=samples[237];
    evidence_["model_mixed_queue"]=QJsonObject{{"samples",240},{"samples_ms",rawSamples},{"while_job_active",concurrent},{"p95_ms",p95},{"p99_ms",p99},{"max_ms",samples.back()},{"max_main_thread_event_ms",measured->maxEventMs},{"main_thread_over_100ms",measured->over100ms},{"job",QJsonObject::fromVariantMap(service->job())},{"boundary","Qt camera command to first frameSwapped after matching synchronization; actual image conversion queue; not OS input or physical display presentation."}};
    QVERIFY(concurrent>=30); QVERIFY(p95<=50 && p99<=100); QCOMPARE(measured->over100ms,0);
    desktop_->clearAsset();
#endif
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void stressTraceCapturesNestedAndLoss() {
    struct Receiver : QObject {
      bool event(QEvent *e) override {
        if(e->type()==QEvent::User) {
          QEvent child(static_cast<QEvent::Type>(QEvent::User+1));
          QCoreApplication::sendEvent(this,&child);
        }
        return true;
      }
    } receiver;
    auto *measured=static_cast<MeasuredApplication *>(QCoreApplication::instance());
    stress_trace::Trace trace({32,8,8,8});
    const auto restore=qScopeGuard([&]{measured->measure=false;measured->stressTrace=nullptr;});
    measured->stressTrace=&trace; measured->measure=true;
    trace.phase(0,stress_trace::Phase::Setup); trace.publish(42);
    QEvent event(QEvent::User); QCoreApplication::sendEvent(&receiver,&event);
    auto *deleted=new QObject; QPointer<QObject> guarded(deleted);
    deleted->deleteLater(); QCoreApplication::sendPostedEvents(deleted,QEvent::DeferredDelete);
    measured->measure=false; measured->stressTrace=nullptr;
    trace.render(true); trace.render(false); trace.stop();
    QVERIFY(!guarded); QVERIFY(trace.complete()); QCOMPARE(trace.callCount(),std::size_t(3));
    QCOMPARE(trace.call(0).id,std::uint64_t(1)); QCOMPARE(trace.call(0).parent,std::uint64_t(0));
    QCOMPARE(trace.call(1).parent,trace.call(0).id); QCOMPARE(trace.call(1).depth,2u);
    QVERIFY(trace.call(0).enter<=trace.call(1).enter && trace.call(1).exit<=trace.call(0).exit);
    QCOMPARE(trace.call(2).type,int(QEvent::DeferredDelete));
    QCOMPARE(trace.renderRecord(1).sync,trace.renderRecord(0).id);
    QCOMPARE(trace.renderRecord(1).publication,std::uint64_t(1));
    QVERIFY(trace.write(root_+"/stress-trace-calibration.jsonl"));
    stress_trace::Trace tiny({1,1,1,1});
    tiny.phase(0,stress_trace::Phase::Setup); tiny.phase(0,stress_trace::Phase::Open);
    tiny.publish(1); tiny.publish(2); tiny.render(true); tiny.render(false);
    const auto parent=tiny.enter(&receiver,1,stress_trace::Clock::now());
    const auto child=tiny.enter(&receiver,1,stress_trace::Clock::now());
    tiny.leave(child,stress_trace::Clock::now()); tiny.leave(parent,stress_trace::Clock::now());
    tiny.stop(); QVERIFY(!tiny.complete()); QCOMPARE(tiny.callLoss(),std::uint64_t(1));
    const auto lost=tiny.summary();
    QCOMPARE(lost.value("operationLoss").toInteger(),1);
    QCOMPARE(lost.value("publicationLoss").toInteger(),1);
    QCOMPARE(lost.value("renderLoss").toInteger(),1);
    stress_trace::Trace incomplete({1,1,1,1});
    incomplete.enter(&receiver,1,stress_trace::Clock::now()); incomplete.stop();
    QVERIFY(!incomplete.complete());
    stress_trace::Trace unwound({1,1,1,1});
    const auto throwing=unwound.enter(&receiver,1,stress_trace::Clock::now());
    unwound.leave(throwing,stress_trace::Clock::now(),true); unwound.stop();
    QVERIFY(!unwound.complete());
    evidence_["stress_trace_calibration"]=QJsonObject{{"normal",trace.summary()},
      {"boundedLoss",lost},{"incomplete",incomplete.summary()},{"unwound",unwound.summary()}};
  }
  void stressTraceOverhead() {
    struct Receiver : QObject {
      std::uint64_t received{};
      bool event(QEvent *) override { ++received; return true; }
    } receiver;
    auto *measured=static_cast<MeasuredApplication *>(QCoreApplication::instance());
    const auto restore=qScopeGuard([&]{measured->measure=false;measured->stressTrace=nullptr;});
    QEvent event(QEvent::User);
    for(int i=0;i<5000;++i) QCoreApplication::sendEvent(&receiver,&event);
    QJsonArray runs;
    constexpr int count=50000;
    for(int block=0;block<3;++block) for(bool enabled:{false,true,true,false}) {
      stress_trace::Trace trace({count,1,1,1});
      measured->stressTrace=enabled?&trace:nullptr; measured->measure=true;
      const auto started=stress_trace::Clock::now();
      for(int i=0;i<count;++i) QCoreApplication::sendEvent(&receiver,&event);
      const double ns=std::chrono::duration<double,std::nano>(stress_trace::Clock::now()-started).count();
      measured->measure=false; measured->stressTrace=nullptr; trace.stop();
      QVERIFY(trace.complete()); QCOMPARE(trace.callCount(),enabled?std::size_t(count):std::size_t(0));
      runs.append(QJsonObject{{"block",block},{"enabled",enabled},{"events",count},
        {"nsPerEvent",ns/count},{"elapsedMs",ns/1e6},{"trace",trace.summary()}});
    }
    QCOMPARE(receiver.received,std::uint64_t(605000));
    evidence_["stress_trace_overhead"]=QJsonObject{{"runs",runs},
      {"boundary","Same empty synchronous sendEvent receiver, ABBA x3; both use the legacy measured notify path. Buffer allocation and JSON serialization excluded. This is a synthetic observer-cost calibration, not a correction to pressure-test latency or proof of zero workload perturbation."}};
  }
  void removeFoldersFromLibrarySidebar() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto picture = temp.filePath("keep.png");
    QVERIFY(QFile::copy(small_ + "/唯一图片.png", picture));
    QStringList folders;
    for (const auto &name : {"A", "B", "C", "D", "E", "F"}) {
      const auto path = temp.filePath(name);
      QVERIFY(QDir().mkpath(path));
      folders.append(path);
    }
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    QVERIFY(QMetaObject::invokeMethod(workspace, "navigate", Q_ARG(QVariant, "browse")));
    auto *library = item("libraryWorkspace");
    QVERIFY(library);
    QVERIFY(QMetaObject::invokeMethod(library, "choose", Q_ARG(QString, "directory")));
    desktop_->navigate(temp.path());
    QTRY_VERIFY(idle() && desktop_->directory() == temp.path());
    auto *list = item("libraryFolderList");
    QVERIFY(list);
    const auto row = [&](const QString &path) -> QQuickItem * {
      for (auto *entry : visualItems(list, "libraryFolderRow"))
        if (entry->property("modelData").toString() == path) return entry;
      return nullptr;
    };
    const auto click = [&](const QString &path, Qt::MouseButton button, Qt::KeyboardModifiers modifiers = {}) {
      QTRY_VERIFY(row(path));
      QSignalSpy frame(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!frame.isEmpty());
      auto *entry = row(path);
      QVERIFY(entry);
      const auto center = entry->mapToScene(entry->boundingRect().center());
      QVERIFY(list->contains(list->mapFromScene(center)));
      QTest::mouseClick(window_, button, modifiers, center.toPoint());
    };

    // Right-clicking a different row targets only that row.
    const auto pictureCard = [&]() -> QQuickItem * {
      for (auto *card : visualItems(library, "libraryCard"))
        if (card->property("path").toString() == picture) return card;
      return nullptr;
    };
    QTRY_VERIFY(pictureCard());
    auto *card = pictureCard();
    QTest::mouseClick(window_, Qt::LeftButton, {}, card->mapToScene(card->boundingRect().center()).toPoint());
    QTRY_COMPARE(library->property("fileActionPath").toString(), picture);
    click(folders[0], Qt::LeftButton, Qt::ControlModifier);
    QTRY_VERIFY(library->property("fileActionPath").toString().isEmpty());
    QTest::keyClick(window_, Qt::Key_Delete, Qt::AltModifier);
    auto *fileDialog = window_->findChild<QObject *>("sourceFileDialog");
    QVERIFY(fileDialog && !fileDialog->property("visible").toBool());
    QTest::mouseClick(window_, Qt::LeftButton, {}, card->mapToScene(card->boundingRect().center()).toPoint());
    QTRY_COMPARE(library->property("fileActionPath").toString(), picture);
    QTest::keyClick(window_, Qt::Key_F2);
    QTRY_VERIFY(fileDialog->property("opened").toBool());
    QTest::keyClick(window_, Qt::Key_Escape);
    QTRY_VERIFY(!fileDialog->property("visible").toBool());
    click(folders[2], Qt::LeftButton, Qt::ControlModifier);
    click(folders[1], Qt::RightButton);
    clickVisibleMenuItem("removeListedFoldersItem");
    QTRY_VERIFY(!row(folders[1]) && row(folders[0]) && row(folders[2]));
    QCOMPARE(desktop_->directory(), temp.path());

    // Right-clicking inside the selection applies the action to all selected rows.
    click(folders[0], Qt::LeftButton, Qt::ControlModifier);
    click(folders[2], Qt::LeftButton, Qt::ControlModifier);
    click(folders[0], Qt::RightButton);
    clickVisibleMenuItem("removeListedFoldersItem");
    QTRY_VERIFY(!row(folders[0]) && !row(folders[2]) && row(folders[3]));

    click(folders[3], Qt::LeftButton, Qt::ControlModifier);
    click(folders[5], Qt::LeftButton, Qt::ShiftModifier);
    click(folders[4], Qt::RightButton);
    clickVisibleMenuItem("removeListedFoldersItem");
    QTRY_VERIFY(!row(folders[3]) && !row(folders[4]) && !row(folders[5]));
    QCOMPARE(desktop_->directory(), temp.path());
    QCOMPARE(desktop_->files()->rowCount(), folders.size() + 1);
    QVERIFY(QFileInfo(picture).isFile());
    for (const auto &path : folders) QVERIFY(QFileInfo(path).isDir());

    desktop_->navigate(folders[0]);
    QTRY_VERIFY(idle() && desktop_->directory() == folders[0]);
    click(temp.path(), Qt::LeftButton);
    QTRY_VERIFY(idle() && desktop_->directory() == temp.path());
    QTRY_VERIFY(row(folders[0]) && !row(folders[1]));
  }

  void removedFolderRecordsPersist() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto parent = temp.filePath("first");
    const auto removed = parent + "/共享";
    const auto kept = temp.filePath("second/共享");
    const auto absent = temp.filePath("已移动");
    for (const auto &path : {removed, kept, absent}) QVERIFY(QDir().mkpath(path));
    for (const auto &path : {removed, kept}) {
      QFile file(path + "/保留.txt");
      QVERIFY(file.open(QIODevice::WriteOnly));
      QCOMPARE(file.write(path.toUtf8()), path.toUtf8().size());
    }
    const auto visit = [&](Desktop &browser, const QString &path) {
      browser.navigate(path);
      QTRY_VERIFY(!browser.busy() && browser.activeTasks() == 0 && browser.directory() == path);
    };
    {
      Desktop browser;
      for (const auto &path : {kept, absent, removed, parent}) visit(browser, path);
      QVERIFY(QDir().rmdir(absent));
      browser.removeListedFolders({removed, absent, parent});
      QCOMPARE(browser.directory(), parent);
      QVERIFY(browser.canBack());
      browser.refresh();
      QTRY_VERIFY(!browser.busy() && browser.activeTasks() == 0);
      for (const auto &path : {removed, absent, parent}) QVERIFY(!browser.recent().contains(path));
      QVERIFY(browser.recent().contains(kept));
    }
    {
      Desktop reopened;
      for (const auto &path : {removed, absent, parent}) QVERIFY(!reopened.recent().contains(path));
      QVERIFY(reopened.recent().contains(kept));
      visit(reopened, parent);
      QVERIFY(!reopened.libraryFileGroups("directory", "").value("folder").toStringList().contains(removed));
      QCOMPARE(reopened.files()->rowCount(), 1);
      QCOMPARE(reopened.files()->index(0, 0).data(FileList::Path).toString(), removed);
      visit(reopened, removed);
      QVERIFY(reopened.recent().contains(removed));
      visit(reopened, parent);
      QVERIFY(reopened.libraryFileGroups("directory", "").value("folder").toStringList().contains(removed));
    }
    for (const auto &path : {removed, kept}) {
      QFile file(path + "/保留.txt");
      QVERIFY(file.open(QIODevice::ReadOnly));
      QCOMPARE(file.readAll(), path.toUtf8());
    }
  }

  void recentHistoryPersistsOnClose() {
    QTRY_VERIFY(idle());
    const auto previous=QSettings{}.value("recent");
    const auto restore=qScopeGuard([&]{QSettings{}.setValue("recent",previous);});
    QStringList expected;
    {
      Desktop history;
      for(const auto &path:{small_,fixture_,small_}) {
        history.navigate(path);
        QTRY_COMPARE(history.directory(),path);
        QTRY_VERIFY(!history.busy() && history.activeTasks()==0);
      }
      expected=history.recent();
      QCOMPARE(expected[0],small_);
      QCOMPARE(expected[1],fixture_);
    } // A close drains all ordered snapshots, including the last navigation.
    QCOMPARE(QSettings{}.value("recent").toStringList(),expected);
  }
  void preparedModelTreesTransferOwnership() {
    ModelDocument document;
    document.name="prepared tree";
    document.skeletonOnly=true;
    document.boneNames={"root","child","child"};
    document.boneParents={-1,0,0};
    document.nodes={QVariantMap{{"id","root"},{"name","root"}},
      QVariantMap{{"id","child"},{"name","child"},{"parent","root"}}};
    auto future=std::async(std::launch::async,[&document] {
      return std::make_pair(ModelScene::prepare(&document),ModelSkeleton::prepare(&document,0,-1));
    });
    auto prepared=future.get();
    QVERIFY(prepared.first.root && !prepared.first.root->model());
    for(auto *node:prepared.second.nodes) QVERIFY(node && !node->model());
    ModelScene scene;
    ModelSkeleton skeleton;
    scene.replace(std::move(prepared.first));
    skeleton.replace(std::move(prepared.second));
    QCOMPARE(scene.rowCount(),1);
    const auto root=scene.index(0,0,scene.index(0,0));
    QCOMPARE(root.data(ModelScene::NodeId).toString(),QString("root"));
    QCOMPARE(scene.rowCount(root),1);
    const auto child=skeleton.indexForNode("bone/2",2);
    QVERIFY(child.isValid());
    QCOMPARE(child.data(ModelSkeleton::JointIndex).toInt(),2);
    QVERIFY(child.data().toString().contains("#2"));
    QCOMPARE(skeleton.details("bone/2",2).value("parentIndex").toInt(),0);
    QVERIFY(!skeleton.details("bone/2",2).value("inPalette").toBool());
    skeleton.setSearchText("child");
    QVERIFY(skeleton.indexForNode("bone/2",2).isValid());
    QPersistentModelIndex old=child;
    skeleton.replace(ModelSkeleton::Prepared{});
    scene.replace(ModelScene::Prepared{});
    QVERIFY(!old.isValid());
    QCOMPARE(skeleton.rowCount(),0);
    QCOMPARE(scene.rowCount(),0);
  }
  void folderBreadcrumbsSurviveUnrelatedChanges() {
    desktop_->navigate(small_);
    QTRY_COMPARE(desktop_->directory(),small_);
    QTRY_VERIFY(idle());
    QTest::qWait(50);
    const auto crumbs=visualItems(window_->contentItem(),"breadcrumbName");
    QVERIFY(!crumbs.isEmpty());
    std::vector<QPointer<QQuickItem>> original;
    for(auto *crumb:crumbs) original.emplace_back(crumb);
    auto *navigation=item("folderNavigation");
    QVERIFY(navigation);
    QSignalSpy changed(navigation,SIGNAL(crumbsChanged()));
    // The real shared notifier also fires for task/file state changes while
    // the directory is identical; it must not rebuild the breadcrumb model.
    for(int i=0;i<5;++i) QVERIFY(QMetaObject::invokeMethod(desktop_.get(),"changed",Qt::DirectConnection));
    QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
    QCOMPARE(changed.count(),0);
    for(const auto &crumb:original) QVERIFY(crumb);
    QCOMPARE(visualItems(window_->contentItem(),"breadcrumbName"),crumbs);
    desktop_->navigate(root_);
    QTRY_COMPARE(desktop_->directory(),root_);
    QTRY_VERIFY(idle());
    QVERIFY(changed.count()>0);
  }
  void modelPanelIncubationCanBeCancelled() {
    try {
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    desktop_->clearAsset();
    QTRY_VERIFY(!item("modelPane") && !item("modelInspector"));
    auto *paneLoader=window_->findChild<QQuickItem *>("modelPaneLoader");
    auto *inspectorLoader=window_->findChild<QQuickItem *>("modelInspectorLoader");
    QVERIFY(paneLoader && inspectorLoader);
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    const auto filesVisible = workspace->property("filesVisible").toBool();
    QQmlIncubationController controlled;
    auto *original=engine_->incubationController();
    QVERIFY(original);
    const auto restore=qScopeGuard([&]{
      desktop_->clearAsset();
      engine_->setIncubationController(original);
      workspace->setProperty("filesVisible", filesVisible);
    });
    workspace->setProperty("filesVisible", false);
    // This controller gates model panels only. Let unrelated file delegates
    // from the preceding directory navigation finish before taking it over.
    QTRY_COMPARE(original->incubatingObjectCount(), 0);
    engine_->setIncubationController(&controlled);
    const QString compactModel=(requireFixture("FORMAVIEW_PSK_FIXTURES") + "/Suzanne.psk");
    desktop_->openPath(compactModel);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),30000);
    // Deliberately withhold the incubation budget. Both panels must yield,
    // even though the model worker has already finished loading its data.
    QTRY_COMPARE(paneLoader->property("status").toInt(),2); // Loader.Loading
    QTRY_COMPARE(inspectorLoader->property("status").toInt(),2);
    QVERIFY(controlled.incubatingObjectCount()>0);
    QVERIFY(!item("modelViewport") && !item("modelInspector"));
    // A replacement model must not cancel and recreate an unfinished inspector.
    // GPU preparation can finish before its nested QML loaders have completed.
    QSignalSpy inspectorActive(inspectorLoader, SIGNAL(activeChanged()));
    const auto animated = QDir(requireFixture("FORMAVIEW_PLAYBACK_FIXTURES")).filePath("animated.gltf");
    desktop_->openPath(animated);
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == animated && session->inspectable(), 30000);
    QCOMPARE(inspectorActive.size(), 0);
    QCOMPARE(inspectorLoader->property("status").toInt(), 2);
    desktop_->clearAsset();
    QTRY_COMPARE(controlled.incubatingObjectCount(),0);
    QCOMPARE(paneLoader->property("status").toInt(),0); // Loader.Null
    QCOMPARE(inspectorLoader->property("status").toInt(),0);
    // A superseded request must not resurrect either cancelled component.
    desktop_->openPath(requireFixture("FORMAVIEW_ANIMATION_TARGET"));
    desktop_->openPath(compactModel);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && session->path()==compactModel,30000);
    const auto panelsReady=[&] {
      controlled.incubateFor(5);
      return paneLoader->property("status").toInt()==1 &&
             inspectorLoader->property("status").toInt()==1;
    };
    QTRY_VERIFY_WITH_TIMEOUT(panelsReady(),10000);
    QVERIFY(item("modelViewport") && item("modelInspector"));
    QCOMPARE(session->path(),compactModel);
    QCOMPARE(item("modelPane")->property("session").value<QObject *>(),session);
    QCOMPARE(item("modelInspector")->property("session").value<QObject *>(),session);
    evidence_["model_panel_incubation"]=QJsonObject{{"cancelledWhileLoading",true},
      {"supersededWithoutStalePanel",true},{"panelsReadyAfterBudget",true}};
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelLoadResourceStress() {
    try {
    auto *session=qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const QString large=requireFixture("FORMAVIEW_ANIMATION_TARGET");
    const QString compactModel=(requireFixture("FORMAVIEW_PSK_FIXTURES") + "/Suzanne.psk");
    auto *measured=static_cast<MeasuredApplication *>(QCoreApplication::instance());
    measured->events=0; measured->maxEventMs=0; measured->over100ms=0; measured->slowEvents={};
    using Phase=stress_trace::Phase;
    const auto trace=std::make_shared<stress_trace::Trace>();
    trace->phase(-1,Phase::Setup);
    const auto publication=connect(session,&ModelSession::frameChanged,this,[trace,session] {
      const auto frame=session->frame(); trace->publish(frame?frame->revision:0);
    });
    const auto synchronized=connect(window_,&QQuickWindow::afterSynchronizing,window_,
      [trace]{trace->render(true);},Qt::DirectConnection);
    const auto swapped=connect(window_,&QQuickWindow::frameSwapped,window_,
      [trace]{trace->render(false);},Qt::DirectConnection);
    measured->stressTrace=trace.get(); measured->measure=true;
    bool finished=false,traceComplete=false;
    const auto finish=[&] {
      if(finished) return;
      finished=true; measured->measure=false; measured->stressTrace=nullptr;
      disconnect(publication); disconnect(synchronized); disconnect(swapped); trace->stop();
      const auto before=stress_trace::Clock::now();
      const auto path=root_+"/stress-trace.jsonl";
      const bool written=trace->write(path);
      const double exportMs=std::chrono::duration<double,std::milli>(stress_trace::Clock::now()-before).count();
      traceComplete=written && trace->complete() && trace->entered()==std::uint64_t(measured->events) && trace->swaps()>0;
      auto summary=trace->summary(); summary["complete"]=traceComplete;
      summary["writeSucceeded"]=written; summary["path"]=path;
      summary["serializationMs"]=exportMs; summary["measuredNotifyEvents"]=measured->events;
      summary["bytesWritten"]=written?QJsonValue(QFileInfo(path).size()):QJsonValue(QJsonValue::Null);
      evidence_["stress_trace"]=summary;
    };
    const auto stop=qScopeGuard([&]{finish();desktop_->clearAsset();});
    QElapsedTimer elapsed; elapsed.start();
    QJsonArray cycles;
    const auto configuredCycles=qEnvironmentVariable("FORMAVIEW_STRESS_CYCLES");
    const auto cycleCount=configuredCycles.isEmpty()?60:configuredCycles.toInt();
    QVERIFY(cycleCount>=60 && cycleCount<=600);
    for(int cycle=0;cycle<cycleCount;++cycle) {
      trace->phase(cycle,Phase::Open);
      desktop_->openPath(large);
      if(cycle%3==0) {
        trace->phase(cycle,Phase::Cancel);
        session->cancel();
        QVERIFY(!session->busy() && !session->frame());
        trace->phase(cycle,Phase::Supersede);
        desktop_->openPath(compactModel);
      } else if(cycle%3==1) {
        trace->phase(cycle,Phase::Supersede); desktop_->openPath(compactModel);
      }
      trace->phase(cycle,Phase::WaitInspect);
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),30000);
      QCOMPARE(session->path(),cycle%3==2?large:compactModel);
      trace->phase(cycle,Phase::WaitView);
      QTRY_VERIFY(window_->findChild<ModelView *>("modelViewport"));
      QPointer<ModelView> view=window_->findChild<ModelView *>("modelViewport");
      QTRY_VERIFY(view->isVisible());
      trace->phase(cycle,Phase::Orbit);
      for(int i=0;i<10;++i) view->orbit(i%2?-.5:.5,.1);
      trace->phase(cycle,Phase::WaitRender);
      QTest::qWait(500);
      trace->phase(cycle,Phase::Clear);
      desktop_->clearAsset();
      trace->phase(cycle,Phase::WaitDestroyed);
      QTRY_VERIFY(!view);
      trace->phase(cycle,Phase::WaitClear);
      QTest::qWait(20);
      QVERIFY(!session->busy() && !session->available() && !session->frame());
      trace->phase(cycle,Phase::Resources);
      const auto memory=formaview::process_memory();
      QVERIFY(memory);
      sampleGpu();
      cycles.append(QJsonObject{{"cycle",cycle},{"elapsed_ms",elapsed.elapsed()},{"rss",static_cast<qint64>(memory->working_set_bytes)},{"private",static_cast<qint64>(memory->private_bytes)},{"gpu",gpuMemory()}});
    }
    evidence_["model_load_resource_stress"]=QJsonObject{{"cycles",cycles},{"camera_commands",cycleCount*10},{"events",measured->events},{"max_event_ms",measured->maxEventMs},{"over_100ms",measured->over100ms},{"slow_events",measured->slowEvents},{"boundary","Repeated actual desktop load/cancel/supersede/render/destroy cycles; cycle count is recorded in cycles. Qt input, not OS input. Main-thread event dispatch timing only; process allocators/driver caches need not return RSS to initial baseline."}};
    finish(); // Freeze and export before any assertion can return from the test.
    QCOMPARE(measured->over100ms,0);
    QVERIFY2(traceComplete,"Stress diagnostic records lost, incomplete, unwound, or not saved; cannot count as a pass");
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelSourceCameraAndSharedMaterial() {
#ifdef FORMAVIEW_MODEL_UI
    const auto sample = requireFixture("FORMAVIEW_CAMERA_MATERIAL_SAMPLE", true);
    if (sample.isEmpty()) QSKIP("Requires the prototype camera/material scene");
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(sample);
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && modelPanelsReady(), 30000);
    QCOMPARE(session->cameras().size(), 2);
    QVERIFY(!session->cameraView() && !session->cameraPath() && !session->cameraFrustum());
    QVERIFY(session->cameraInfo().value("valid").toBool());
    QVERIFY(!session->cameraInfo().value("focalMm").isValid());
    auto *view = qobject_cast<ModelView *>(item("modelViewport")); QVERIFY(view);
    view->orbit(18, 8);
    const auto free = view->cameraState();
    QVERIFY(item("modelCameraView"));
    auto *scroll = item("modelSceneScroll"); QVERIFY(scroll);
    auto *flick = scroll->property("contentItem").value<QQuickItem *>(); QVERIFY(flick);
    const auto controlPosition = item("modelCameraView")->mapToItem(scroll, QPointF(0,0));
    flick->setProperty("contentY", controlPosition.y()-scroll->height()*.7);
    QTest::qWait(50);
    QVERIFY(QMetaObject::invokeMethod(item("modelCameraView"), "clicked"));
    QTRY_VERIFY(session->cameraView());
    QTRY_VERIFY(std::abs(view->width()/view->height()-16./9.) < .001);
    auto projection = session->sourceCameraMatrix(2.);
    QVERIFY(projection);
    const auto doc = session->documentSnapshot();
    const auto point = (QVector3D(.5,.5,0)-doc->center)/doc->radius;
    const auto projected = projection->map(point);
    QVERIFY(std::abs(projected.x()) < .001 && std::abs(projected.y()) < .001);
    view->orbit(30, 30); view->panBy(40, 40); view->zoomBy(2);
    QCOMPARE(view->cameraState(), free);
    session->selectCamera(1);
    QTRY_VERIFY(std::abs(view->width()/view->height()-1.) < .001);
    QCOMPARE(session->cameraInfo().value("projection").toString(), "orthographic");
    projection = session->sourceCameraMatrix(1.); QVERIFY(projection);
    const auto right = projection->map((QVector3D(2.5,.5,0)-doc->center)/doc->radius);
    QVERIFY(std::abs(right.x()-1.) < .001); // xmag=2 means four source units wide.
    QVERIFY(QMetaObject::invokeMethod(item("modelCameraView"), "clicked"));
    QTRY_VERIFY(!session->cameraView());
    QCOMPARE(view->cameraState(), free);
    session->selectCamera(0);
    session->setClipIndex(1);
    session->seek(0);
    const auto before = session->cameraInfo().value("position");
    session->seek(1);
    QVERIFY(session->cameraInfo().value("position") != before);
    QVERIFY(session->cameraInfo().value("pathMoving").toBool());
    QVERIFY(session->cameraInfo().value("pathCount").toInt() > 1);
    session->setCameraFrustum(true);
    session->setCameraPath(true);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && session->renderedStateCurrent(), 10000);
    QVERIFY(session->renderStateForTest().cameraFrustum && session->renderStateForTest().cameraPath);
    QVERIFY(QMetaObject::invokeMethod(item("modelFrameCamera"), "clicked"));
    QTest::qWait(100);
    QVERIFY(window_->grabWindow().save(root_ + "/source-camera-free.png"));
    session->setCameraView(true);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && session->renderedStateCurrent(), 10000);
    QVERIFY(!session->renderStateForTest().cameraFrustum && !session->renderStateForTest().cameraPath);
    QTest::qWait(100);
    QVERIFY(window_->grabWindow().save(root_ + "/source-camera-view.png"));
    session->setCameraView(false);
    session->selectMesh(0);
    QCOMPARE(session->materialInfo().value("sharedMeshes").toStringList().size(), 2);
    const auto image = small_ + "/唯一图片.png";
    session->associateTexture(image);
    QTRY_VERIFY_WITH_TIMEOUT(!session->textureBusy() && session->inspectable(), 10000);
    QCOMPARE(session->texturePath(), image);
    session->selectMesh(1);
    QCOMPARE(session->texturePath(), image);
    QCOMPARE(session->textureRequestInfo().value("status").toString(), "ready");
    session->removeTexture();
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(), 10000);
    QVERIFY(!session->canClearTexture());
    session->selectMesh(0); QVERIFY(!session->canClearTexture());
    session->associateTexture(image);
    session->selectMesh(1);
    session->cancelTexture();
    QTest::qWait(100);
    QVERIFY(!session->canClearTexture());
    QCOMPARE(session->textureRequestInfo().value("status").toString(), "cancelled");
    session->retryTexture();
    QTRY_VERIFY_WITH_TIMEOUT(!session->textureBusy() && session->inspectable(), 10000);
    QCOMPARE(session->texturePath(), image);
    session->selectMesh(0); QCOMPARE(session->texturePath(), image);
    session->selectMesh(2); QVERIFY(!session->canClearTexture());
    QFile input(sample); QVERIFY(input.open(QIODevice::ReadOnly));
    const auto sourceBytes = input.readAll(); input.close();
    auto fixture = QJsonDocument::fromJson(sourceBytes).object();
    auto materials = fixture["materials"].toArray();
    auto independent = materials[1].toObject();
    independent["name"] = materials[0].toObject()["name"]; materials[1] = independent;
    fixture["materials"] = materials;
    auto meshes = fixture["meshes"].toArray(); auto mesh = meshes[0].toObject();
    auto primitives = mesh["primitives"].toArray();
    auto missing = primitives[1].toObject(); auto attributes = missing["attributes"].toObject();
    attributes.remove("TEXCOORD_0"); missing["attributes"] = attributes; primitives[1] = missing;
    mesh["primitives"] = primitives; meshes[0] = mesh; fixture["meshes"] = meshes;
    const auto path = root_ + "/shared-material-missing-uv.gltf";
    QFile output(path); QVERIFY(output.open(QIODevice::WriteOnly)); output.write(QJsonDocument(fixture).toJson()); output.close();
    desktop_->openPath(path);
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == path && session->inspectable() && modelPanelsReady(), 30000);
    QVERIFY(!session->cameraView() && !session->cameraPath() && !session->cameraFrustum());
    session->selectMesh(0); session->selectUV(0);
    QVERIFY(!session->materialInfo().value("canAssociate").toBool());
    session->associateTexture(image);
    QVERIFY(!session->textureBusy() && !session->canClearTexture());
    session->selectUV(1);
    QVERIFY(session->materialInfo().value("canAssociate").toBool());
    session->associateTexture(image);
    QTRY_VERIFY_WITH_TIMEOUT(!session->textureBusy() && session->inspectable(), 10000);
    session->selectMesh(1); QCOMPARE(session->texturePath(), image);
    const auto links = session->renderStateForTest().textures;
    QCOMPARE(links[0].at(0).uv, 1);
    QCOMPARE(links[1].at(0).uv, 0); // TEXCOORD_1 occupies index 0 in this mesh.
    session->selectMesh(2);
    QCOMPARE(session->materials()[0], materials[0].toObject()["name"].toString());
    QVERIFY(!session->canClearTexture());
    QCOMPARE(session->materialInfo().value("sharedMeshes").toStringList().size(), 1);
    QVERIFY(QMetaObject::invokeMethod(item("modelInspectorTab2"), "clicked"));
    session->selectMesh(1);
    QTest::qWait(100);
    QVERIFY(window_->grabWindow().save(root_ + "/shared-material.png"));
    QVERIFY(input.open(QIODevice::ReadOnly)); QCOMPARE(input.readAll(), sourceBytes);
    auto optionalCamera = QJsonDocument::fromJson(sourceBytes).object();
    auto cameras = optionalCamera["cameras"].toArray();
    auto camera = cameras[0].toObject(); auto perspective = camera["perspective"].toObject();
    perspective.remove("aspectRatio"); perspective.remove("zfar");
    camera["perspective"] = perspective; cameras[0] = camera; optionalCamera["cameras"] = cameras;
    const auto optionalPath = root_ + "/camera-optional-projection.gltf";
    QFile optionalFile(optionalPath); QVERIFY(optionalFile.open(QIODevice::WriteOnly));
    optionalFile.write(QJsonDocument(optionalCamera).toJson()); optionalFile.close();
    desktop_->openPath(optionalPath);
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == optionalPath && session->inspectable(), 30000);
    QVERIFY(!session->cameraInfo().value("aspect").isValid());
    QVERIFY(session->cameraInfo().value("infiniteFar").toBool());
    const auto narrow = session->sourceCameraMatrix(1.), wide = session->sourceCameraMatrix(2.);
    QVERIFY(narrow && wide);
    QVERIFY(std::abs((*narrow)(0,0) - 2*(*wide)(0,0)) < .001);
    session->setCameraView(true); QVERIFY(session->cameraView());
    auto nodes = optionalCamera["nodes"].toArray(); auto invalid = nodes[1].toObject();
    invalid["scale"] = QJsonArray{0,0,0}; nodes[1] = invalid; optionalCamera["nodes"] = nodes;
    const auto invalidPath = root_ + "/camera-singular.gltf";
    QFile invalidFile(invalidPath); QVERIFY(invalidFile.open(QIODevice::WriteOnly));
    invalidFile.write(QJsonDocument(optionalCamera).toJson()); invalidFile.close();
    desktop_->openPath(invalidPath);
    QTRY_VERIFY_WITH_TIMEOUT(session->path() == invalidPath && session->inspectable(), 30000);
    QVERIFY(!session->sourceCameraMatrix(1.));
    session->setCameraView(true); QVERIFY(!session->cameraView());
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelMaterialWorkflow() {
#ifdef FORMAVIEW_MODEL_UI
    const auto sample = requireFixture("FORMAVIEW_MULTI_UV_SAMPLE", true);
    if (sample.isEmpty()) QSKIP("Requires the prototype multi-UV sample");
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); desktop_->setLanguage("zh-CN"); });
    QFile input(sample); QVERIFY(input.open(QIODevice::ReadOnly));
    auto fixture = QJsonDocument::fromJson(input.readAll()).object();
    input.close();
    QImage source(8, 8, QImage::Format_RGBA8888); source.fill(Qt::red);
    QByteArray png; QBuffer buffer(&png); QVERIFY(buffer.open(QIODevice::WriteOnly));
    QVERIFY(source.save(&buffer, "PNG"));
    fixture["images"] = QJsonArray{QJsonObject{{"uri", "data:image/png;base64," + QString::fromLatin1(png.toBase64())}}};
    fixture["textures"] = QJsonArray{QJsonObject{{"source", 0}}};
    const QJsonObject uvTransform{{"offset", QJsonArray{.25, .5}}, {"scale", QJsonArray{2, 3}}};
    const QJsonObject colorTexture{{"index", 0}, {"texCoord", 1},
      {"extensions", QJsonObject{{"KHR_texture_transform", uvTransform}}}};
    const QJsonObject pbr{{"baseColorTexture", colorTexture}};
    const QJsonObject sourceMaterial{{"name", "Source <material>"}, {"pbrMetallicRoughness", pbr}};
    fixture["materials"] = QJsonArray{sourceMaterial, sourceMaterial, sourceMaterial};
    fixture["extensionsUsed"] = QJsonArray{"KHR_texture_transform"};
    auto meshes = fixture["meshes"].toArray();
    for (int i = 0; i < meshes.size(); ++i) {
      auto mesh = meshes[i].toObject(); auto primitives = mesh["primitives"].toArray();
      for (int j = 0; j < primitives.size(); ++j) {
        auto primitive = primitives[j].toObject(); primitive["material"] = j; primitives[j] = primitive;
      }
      mesh["primitives"] = primitives; meshes[i] = mesh;
    }
    fixture["meshes"] = meshes;
    const auto path = root_ + "/material-workflow.gltf";
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    const auto bytes = QJsonDocument(fixture).toJson();
    QCOMPARE(file.write(bytes), bytes.size()); file.close();
    desktop_->openPath(path);
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() && modelPanelsReady(), 30000);
    QVERIFY(session->uvSets().size() >= 2);
    const auto info = session->materialInfo();
    QCOMPARE(info.value("sourceUV").toString(), session->uvSets()[1]);
    const auto transform = info.value("uvTransform").toList();
    QCOMPARE(transform.size(), 6);
    QCOMPARE(transform[0].toDouble(), 2.);
    QCOMPARE(transform[2].toDouble(), .25);
    QCOMPARE(transform[4].toDouble(), 3.);
    QCOMPARE(transform[5].toDouble(), .5);
    const auto sourceTexture = session->texturePath();
    QVERIFY(!sourceTexture.isEmpty());

    auto *inspector = item("modelInspector"); QVERIFY(inspector);
    QVERIFY(QMetaObject::invokeMethod(item("modelInspectorTab2"), "clicked"));
    QTRY_VERIFY(item("modelMaterialPanel") && item("modelApplyWorkspaceTexture"));
    desktop_->addLibraryFiles({QUrl::fromLocalFile(small_ + "/唯一图片.png")});
    item("modelMaterialPanel")->setProperty("selectedImage", small_ + "/唯一图片.png");
    QTRY_VERIFY(item("modelApplyWorkspaceTexture")->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(item("modelApplyWorkspaceTexture"), "clicked"));
    QTRY_VERIFY_WITH_TIMEOUT(!session->textureBusy() && session->inspectable(), 10000);
    QCOMPARE(session->texturePath(), small_ + "/唯一图片.png");
    QCOMPARE(session->textureRequestInfo().value("status").toString(), "ready");
    QVERIFY(session->canClearTexture());
    const auto linked = session->texturePath();
    const auto invalid = root_ + "/retry-texture.png";
    QFile broken(invalid); QVERIFY(broken.open(QIODevice::WriteOnly)); broken.write("not an image"); broken.close();
    session->associateTexture(invalid);
    QTRY_VERIFY_WITH_TIMEOUT(!session->textureBusy(), 10000);
    QCOMPARE(session->textureRequestInfo().value("status").toString(), "error");
    QCOMPARE(session->texturePath(), linked);
    QTRY_VERIFY(item("modelRetryTexture"));
    source.fill(Qt::green); QVERIFY(source.save(invalid, "PNG"));
    session->selectUV(1); // Retry must retain the request's original channel 0.
    QVERIFY(QMetaObject::invokeMethod(item("modelRetryTexture"), "clicked"));
    QTRY_VERIFY_WITH_TIMEOUT(!session->textureBusy() && session->inspectable(), 10000);
    QCOMPARE(session->texturePath(), invalid);
    QCOMPARE(session->uvIndex(), 0);
    QCOMPARE(session->textureRequestInfo().value("status").toString(), "ready");
    session->associateTexture(small_ + "/唯一图片.png");
    QVERIFY(session->textureBusy());
    QTRY_VERIFY(item("modelCancelTexture"));
    QVERIFY(QMetaObject::invokeMethod(item("modelCancelTexture"), "clicked"));
    QVERIFY(!session->textureBusy());
    QCOMPARE(session->textureRequestInfo().value("status").toString(), "cancelled");
    QTest::qWait(200); // The queued decode result must not replace the retained texture.
    QCOMPARE(session->texturePath(), invalid);
    session->setMode(1);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(), 10000);
    session->setMode(0);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(), 10000);
    QCOMPARE(session->textureRequestInfo().value("status").toString(), "cancelled");
    session->retryTexture();
    QTRY_VERIFY_WITH_TIMEOUT(!session->textureBusy() && session->inspectable(), 10000);
    QCOMPARE(session->texturePath(), linked);
    item("modelSourceTextureUV")->setProperty("checked", true);
    desktop_->setLanguage("en");
    QTest::qWait(150);
    QVERIFY(window_->grabWindow().save(root_ + "/material-inspector.png"));
    QVERIFY(QMetaObject::invokeMethod(item("modelClearTexture"), "clicked"));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(), 10000);
    QCOMPARE(session->texturePath(), sourceTexture);
    QVERIFY(!session->canClearTexture());
    QCOMPARE(session->materialInfo().value("uvTransform"), info.value("uvTransform"));
    QFile unchanged(path); QVERIFY(unchanged.open(QIODevice::ReadOnly)); QCOMPARE(unchanged.readAll(), bytes);
    session->associateTexture(invalid);
    desktop_->clearAsset();
    QTRY_VERIFY(!session->available());
    QTest::qWait(200);
    QVERIFY(session->textureRequestInfo().isEmpty());
    QVERIFY(!session->textureBusy());
#else
    QSKIP("Model UI is disabled");
#endif
  }
  void modelPreviewIntegration() {
    try {
    QTest::failOnWarning(QRegularExpression(".*index is not valid.*"));
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const QStringList samples{
        requireFixture("FORMAVIEW_ANIMATION_TARGET"),
        (requireFixture("FORMAVIEW_PSK_FIXTURES") + "/Suzanne.psk"),
        (requireFixture("FORMAVIEW_PSK_FIXTURES") + "/CS_Sarge_S0_Skelmesh.pskx")};
    QJsonArray reports;
    for (const auto &path : samples) {
      QVERIFY2(QFileInfo::exists(path), qPrintable(path));
      desktop_->openPath(path);
      QTRY_COMPARE_WITH_TIMEOUT(session->path(), path, 10000);
      QTRY_VERIFY_WITH_TIMEOUT(session->available() || !session->error().isEmpty(), 30000);
      QVERIFY2(session->error().isEmpty(), qPrintable(session->error()));
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
      QVERIFY(session->frame());
      QVERIFY(session->frame()->vertices.size() >= 3);
      QTRY_VERIFY(window_->findChild<ModelView *>("modelViewport"));
      QPointer<ModelView> view = window_->findChild<ModelView *>("modelViewport");
      QVERIFY(view->isVisible());
      QTest::qWait(300);
      QVERIFY(view);
      const auto name = QFileInfo(path).completeBaseName();
      QVERIFY(captureWindow(window_).save(root_ + "/model-" + name + ".png"));
      const auto frame = session->frame();
      const auto oldMesh = session->meshIndex(), oldBinding = session->bindingIndex();
      view->orbit(30, 20); view->panBy(10, -5); view->zoomBy(1.2); view->fit(true);
      QCOMPARE(session->frame(), frame); // Camera never copies/reuploads geometry.
      if (!session->uvSets().isEmpty()) {
        session->setMode(1);
        QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
        QVERIFY(session->frame()->lines);
        QVERIFY(!session->frame()->vertices.empty());
        QTest::qWait(120);
        QVERIFY(captureWindow(window_).save(root_ + "/uv-" + name + ".png"));
      }
      session->setMode(2);
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
      if (session->bindingIndex() >= 0) {
        QVERIFY(session->frame()->heat);
        QVERIFY(!session->frame()->vertices.empty());
      }
      session->setMode(0);
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
      QCOMPARE(session->meshIndex(), oldMesh);
      QCOMPARE(session->bindingIndex(), oldBinding);
      const auto sourceTextures=session->frame()->textures;
      const auto sourceTexturePath=session->texturePath();
      session->associateTexture(small_ + "/唯一图片.png");
      QTRY_VERIFY_WITH_TIMEOUT(!session->textureBusy(),10000);
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
      QVERIFY2(session->textureError().isEmpty(),qPrintable(session->textureError()));
      QCOMPARE(session->texturePath(),small_ + "/唯一图片.png");
      QVERIFY(!session->frame()->textures.empty());
      QVERIFY(std::any_of(session->frame()->draws.begin(),session->frame()->draws.end(),[](const auto &d){return d.texture>=0;}));
      QTest::qWait(100);
      QVERIFY(captureWindow(window_).save(root_ + "/texture-" + name + ".png"));
      session->removeTexture();
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
      QCOMPARE(session->texturePath(),sourceTexturePath);
      QCOMPARE(session->frame()->textures,sourceTextures);
      reports.append(QJsonObject{{"path",path},{"info",QJsonObject::fromVariantMap(session->info())},
                                 {"meshes",QJsonArray::fromStringList(session->meshes())},
                                 {"uvSets",QJsonArray::fromStringList(session->uvSets())},
                                 {"vertices",static_cast<qint64>(frame->vertices.size())}});
    }
    // Latest request and cancellation must reject previous asynchronous results.
    const auto payload=[](auto write){QByteArray b;QDataStream s(&b,QIODevice::WriteOnly);s.setByteOrder(QDataStream::LittleEndian);s.setFloatingPointPrecision(QDataStream::SinglePrecision);write(s);return b;};
    QByteArray synthetic;
    const auto block=[&](const char *name,int stride,const QByteArray &data){QByteArray n(name);n.resize(20,'\0');synthetic+=n;synthetic+=payload([&](QDataStream &s){s<<qint32(1999801)<<qint32(stride)<<qint32(stride?data.size()/stride:0);});synthetic+=data;};
    block("ACTRHEAD",0,{});
    block("REFSKELT",120,payload([](QDataStream &s){for(int i=0;i<8;++i){QByteArray n="Bone"+QByteArray::number(i);n.resize(64,'\0');s.writeRawData(n.constData(),n.size());s<<qint32(0)<<qint32(i==0?7:0)<<qint32(0);s<<0.F<<0.F<<0.F<<1.F<<0.F<<0.F<<0.F<<1.F<<1.F<<1.F<<1.F;}}));
    block("PNTS0000",12,payload([](QDataStream &s){s<<-1.F<<0.F<<-1.F<<1.F<<0.F<<-1.F<<0.F<<0.F<<1.F;}));
    block("VTXW0000",16,payload([](QDataStream &s){for(quint32 i=0;i<3;++i)s<<i<<float(i)<<-1.F<<quint32(0);}));
    block("FACE0000",12,payload([](QDataStream &s){s<<quint16(0)<<quint16(1)<<quint16(2)<<quint8(0)<<quint8(0)<<quint32(1);}));
    block("MATT0000",88,payload([](QDataStream &s){QByteArray n("Fixture");n.resize(64,'\0');s.writeRawData(n.constData(),n.size());for(int i=0;i<6;++i)s<<qint32(0);}));
    block("RAWWEIGHTS",12,payload([](QDataStream &s){for(quint32 i=0;i<8;++i)s<<float(std::ldexp(1.0,-int(i)-1))<<quint32(0)<<i;s<<0.F<<quint32(1)<<quint32(0);}));
    const auto syntheticPath=root_+"/all-eight-raw.psk";
    QFile fixture(syntheticPath);QVERIFY(fixture.open(QIODevice::WriteOnly));QCOMPARE(fixture.write(synthetic),synthetic.size());fixture.close();
    session->open(syntheticPath);
    QTRY_VERIFY_WITH_TIMEOUT(session->available()||!session->error().isEmpty(),10000);
    QVERIFY2(session->available(),qPrintable(session->error()));
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(),10000);
    session->pick(QMatrix4x4{},QPointF(-.6,-.6));
    QCOMPARE(session->picked().value("point").toUInt(),0U);
    QCOMPARE(session->influences().size(),8);
    QCOMPARE(session->picked().value("sum").toDouble(),.99609375);
    session->pick(QMatrix4x4{},QPointF(.6,-.6));
    QCOMPARE(session->picked().value("point").toUInt(),1U);
    QCOMPARE(session->influences().size(),1);
    QCOMPARE(session->influences()[0].toMap().value("weight").toDouble(),0.0);
    session->pick(QMatrix4x4{},QPointF(0,.6));
    QCOMPARE(session->picked().value("point").toUInt(),2U);
    QVERIFY(session->influences().isEmpty());
    for (int i=0;i<6;++i) { session->open(samples[0]); session->open(samples[1]); }
    QTRY_VERIFY_WITH_TIMEOUT(session->available(), 30000);
    QCOMPARE(session->path(),samples[1]);
    session->open(samples[0]); session->cancel();
    QTest::qWait(400);
    QVERIFY(!session->available()); QVERIFY(!session->busy()); QVERIFY(!session->frame());
    session->open(root_ + "/missing.fbx");
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 10000);
    QVERIFY(!session->available()); QVERIFY(!session->error().isEmpty());
    desktop_->clearAsset();
    evidence_["model_preview"] = reports;
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
#endif
  void modelAnimationProperties_data() {
    QTest::addColumn<QString>("sample");
    QTest::newRow("psa") << qEnvironmentVariable("FORMAVIEW_ANIMATION_SAMPLE");
    const auto fbx = qEnvironmentVariable("FORMAVIEW_ANIMATION_FBX_SAMPLE");
    if (!fbx.isEmpty())
      QTest::newRow("animation-only-fbx") << fbx;
  }
  void modelAnimationProperties() {
    QFETCH(QString, sample);
    if (sample.isEmpty())
      QSKIP("Set FORMAVIEW_ANIMATION_SAMPLE to a real PSA sample");
    QVERIFY(QFileInfo::exists(sample));
    // A QML binding may read any exposed property, including those on hidden
    // mesh panels. Inspect a separate session on every notification so a C++
    // exception is reported at its property rather than crossing the QML VM.
    ModelSession session;
    QSignalSpy animationNotifications(&session, &ModelSession::animChanged);
    QStringList failures;
    const auto readProperties = [&] {
      for (int i = QObject::staticMetaObject.propertyCount();
           i < session.metaObject()->propertyCount(); ++i) {
        const auto property = session.metaObject()->property(i);
        if (!property.isReadable())
          continue;
        try {
          (void)property.read(&session);
        } catch (const std::exception &error) {
          failures.append(QString::fromLatin1(property.name()) + ": " +
                          QString::fromUtf8(error.what()));
        }
      }
    };
    connect(&session, &ModelSession::changed, &session, readProperties);
    connect(&session, &ModelSession::animChanged, &session, readProperties);
    readProperties();
    session.open(sample);
    QTRY_VERIFY_WITH_TIMEOUT(!session.busy(), 20000);
    QVERIFY2(session.inspectable(), qPrintable(session.error() + session.frameError()));
    QVERIFY(session.animated());
    QVERIFY(session.meshes().isEmpty());
    QVERIFY(animationNotifications.count() >= 2); // Clear + landing notify.
    QVERIFY2(failures.isEmpty(), qPrintable(failures.join('\n')));
    QVERIFY(session.uvBackground().isEmpty());
    QVERIFY(!session.canClearTexture());
    // Mesh-only commands can still be invoked by a stale selection callback.
    session.selectBinding(-1);
    session.removeTexture();
    session.classifyMesh("not-a-mesh", 0, false);
    session.restoreClassification();
    session.seek(session.clipInfo().value("end").toDouble());
    const auto beforeClear = animationNotifications.count();
    session.clear();
    readProperties();
    QVERIFY2(failures.isEmpty(), qPrintable(failures.join('\n')));
    QVERIFY(!session.available());
    QVERIFY(animationNotifications.count() > beforeClear);
    QVERIFY(session.clipInfo().isEmpty());
  }
  void modelAnimationPlayback() {
    try {
    // M07 integration: real animation sample through the product session -
    // clips, inline playback, seek/step/clip switching and the timeline bar.
    // Skipped unless FORMAVIEW_ANIMATION_SAMPLE points at a real PSA/FBX.
    const auto sample =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_SAMPLE"));
    if (!sample.exists()) {
      QSKIP("Set FORMAVIEW_ANIMATION_SAMPLE to a real animation sample");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] {
      // Also forget the session reference memory so later tests in this
      // process start from a clean pairing state.
      if (!session->busy())
        session->setAnimationReference(QString());
      desktop_->clearAsset();
    });
    QSignalSpy qmlWarnings(engine_.get(), &QQmlEngine::warnings);
    desktop_->openPath(sample.absoluteFilePath());
    // Desktop routes the request asynchronously. !busy is also true before
    // the model request starts, so it is not an arrival condition.
    QTRY_COMPARE_WITH_TIMEOUT(session->path(), sample.absoluteFilePath(), 20000);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() ||
                                !session->error().isEmpty() ||
                                !session->frameError().isEmpty(),
                            20000);
    QVERIFY2(session->inspectable(), qPrintable(session->error() + session->frameError()));
    QVERIFY(session->animated());
    const auto reference = requireFixture("FORMAVIEW_ANIMATION_REFERENCE", true);
    if (!reference.isEmpty() && sample.suffix().compare("psa", Qt::CaseInsensitive) == 0) {
      session->setAnimationReference(reference);
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 20000);
      QVERIFY2(session->inspectable(), qPrintable(session->error()));
      const auto companion = requireFixture("FORMAVIEW_ANIMATION_COMPANION", true);
      if (!companion.isEmpty()) {
        session->setAnimationCompanion(companion);
        QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 20000);
        QVERIFY2(session->inspectable(), qPrintable(session->error()));
      }
    }
    QVERIFY(session->clips().size() >= 1);
    const auto info = session->clipInfo();
    QVERIFY(info.contains("start") && info.contains("lastFrame"));
    QVERIFY(session->frame() && !session->frame()->vertices.empty());
    QTRY_VERIFY(item("modelAnimationBarHost") &&
                item("modelAnimationBarHost")->isVisible());
    auto *options = item("animOptions");
    QTRY_VERIFY(options && options->isVisible());
    if (!options->property("checked").toBool()) {
      options->forceActiveFocus(Qt::TabFocusReason);
      QTest::keyClick(window_, Qt::Key_Space);
    }
    QTRY_VERIFY(item("animRootLock"));
    if (session->info().value("psa").toBool()) {
      window_->requestActivate();
      QTRY_COMPARE(QGuiApplication::focusWindow(), window_);
      QSignalSpy toolbarFrame(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!toolbarFrame.isEmpty());
      auto *rootOptions = item("animRootOptions");
      QVERIFY(rootOptions && rootOptions->isEnabled());
      QSignalSpy optionsClicked(rootOptions, SIGNAL(clicked()));
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
          rootOptions->mapToScene({rootOptions->width()/2, rootOptions->height()/2}).toPoint());
      QCOMPARE(optionsClicked.count(), 1);
      QTRY_VERIFY(item("animDetailsToggle"));
      auto *rootMenu = rootOptions->findChild<QObject *>("animRootMenu");
      QVERIFY(rootMenu);
      QTRY_VERIFY(rootMenu->property("opened").toBool());
      auto *details = item("animDetailsToggle");
      if (!details->property("checked").toBool()) {
        // The menu can be vertically constrained by the bottom timeline.
        // Activate its real checkable item through the keyboard.
        details->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(details->hasActiveFocus());
        QSignalSpy triggered(details, SIGNAL(triggered()));
        QTest::keyClick(window_, Qt::Key_Space);
        QCOMPARE(triggered.count(), 1);
      } else {
        QTest::keyClick(window_, Qt::Key_Escape);
      }
      QTRY_VERIFY(item("animPairingMenuButton"));
      auto *menuButton = item("animPairingMenuButton");
      QVERIFY(menuButton && menuButton->isVisible());
      QSignalSpy pairingFrame(window_, &QQuickWindow::frameSwapped);
      window_->update();
      QTRY_VERIFY(!pairingFrame.isEmpty());
      QSignalSpy pairingClicked(menuButton, SIGNAL(clicked()));
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
          menuButton->mapToScene({menuButton->width() / 2, menuButton->height() / 2}).toPoint());
      QCOMPARE(pairingClicked.count(), 1);
      QTRY_VERIFY(item("animReference") && item("animReference")->isVisible());
      QVERIFY(item("animReference")->isEnabled());
      QCOMPARE(item("animCompanion")->isEnabled(), !session->info().value("referencePath").toString().isEmpty());
      QTest::keyClick(window_, Qt::Key_Escape);
      QTRY_VERIFY(!item("animReference") || !item("animReference")->isVisible());
    }
    QTRY_COMPARE(item("animScrubber")->property("from").toDouble(),
                 info.value("start").toDouble());
    QTRY_COMPARE(item("animScrubber")->property("to").toDouble(),
                 info.value("end").toDouble());
    QVERIFY(!item("animTime")->property("text").toString().contains("undefined"));
    QCOMPARE(qmlWarnings.count(), 0);
    // Inline playback advances real seconds and keeps publishing frames.
    const auto revisionBefore =
        session->frame() ? session->frame()->revision : std::uint64_t{0};
    session->togglePlay();
    QVERIFY(session->playing());
    for (int i = 0; i < 40 && session->playing(); ++i)
      QTest::qWait(25);
    QVERIFY(session->time() > info.value("start").toDouble());
    QVERIFY(session->frame() &&
            session->frame()->revision > revisionBefore);
    session->togglePlay();
    QVERIFY(!session->playing());
    const double paused = session->time();
    QTest::qWait(60);
    auto *guideView = qobject_cast<ModelView *>(item("modelViewport"));
    QVERIFY(guideView);
    QCOMPARE(session->frame()->gridVertices, std::uint32_t(84));
    QCOMPARE(session->frame()->guides.size(), std::size_t(102));
    const auto guideCamera = guideView->cameraState();
    const auto clickGuide = [&](const char *name) {
      auto *control = item(name);
      QVERIFY(control && control->isVisible());
      QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
          control->mapToScene({control->width() / 2, control->height() / 2}).toPoint());
      QTest::qWait(80);
    };
    const auto viewportPixels = [&] {
      const auto snapshot = captureWindow(window_);
      const auto scale = snapshot.width() / double(window_->width());
      const auto top = guideView->mapToScene(QPointF());
      return snapshot.copy(QRect(int(top.x() * scale), int(top.y() * scale),
                                 int(guideView->width() * scale), int(guideView->height() * scale)));
    };
    QVERIFY(!guideView->gridVisible() && !guideView->axesVisible());
    clickGuide("modelGroundGrid");
    clickGuide("modelOriginAxes");
    QTRY_VERIFY(guideView->gridVisible() && guideView->axesVisible());
    const auto guidesOn = viewportPixels();
    clickGuide("modelGroundGrid");
    QVERIFY(!guideView->gridVisible() && guideView->axesVisible());
    const auto axesOnly = viewportPixels();
    QVERIFY2(guidesOn != axesOnly, "grid toggle must change actual animation viewport pixels");
    clickGuide("modelOriginAxes");
    QVERIFY(!guideView->gridVisible() && !guideView->axesVisible());
    QVERIFY2(axesOnly != viewportPixels(), "axes toggle must change actual animation viewport pixels");
    QCOMPARE(guideView->cameraState(), guideCamera);
    clickGuide("modelGroundGrid");
    clickGuide("modelOriginAxes");
    const auto image = captureWindow(window_);
    auto *animatedView = item("modelViewport");
    QVERIFY(animatedView);
    const auto top = animatedView->mapToScene(QPointF(0, 0));
    auto *animationBar = item("modelAnimationBarHost");
    QVERIFY(animationBar);
    QVERIFY(animationBar->property("radius").toDouble() > 0);
    const auto barTop = animationBar->mapToScene(QPointF(0, 0)).y();
    const double scaleX = double(image.width()) / window_->width();
    const double scaleY = double(image.height()) / window_->height();
    const auto region = QRectF(top, QSizeF(animatedView->width(),
        std::max(0.0, std::min(animatedView->height(), barTop - top.y()))));
    QRect skeletonPixels;
    int visibleSkeletonPixels = 0;
    for (int y = std::max(0, int(region.top() * scaleY));
         y < std::min(image.height(), int(region.bottom() * scaleY)); ++y)
      for (int x = std::max(0, int(region.left() * scaleX));
           x < std::min(image.width(), int(region.right() * scaleX)); ++x) {
        const auto colour = image.pixelColor(x, y);
        if (colour.red() > 130 && colour.green() > 70 &&
            colour.red() > colour.green() * 1.05 &&
            colour.blue() < colour.green() * .9) {
          ++visibleSkeletonPixels;
          skeletonPixels = skeletonPixels.united(QRect(x, y, 1, 1));
        }
      }
    QVERIFY2(visibleSkeletonPixels > 10 && skeletonPixels.width() > 20 &&
                 skeletonPixels.height() > 20,
             "Animation must produce a visible skeleton, not an empty viewport or one clipped line");
    evidence_["animation_skeleton_pixels"] = visibleSkeletonPixels;
    const auto oldLanguage = desktop_->language();
    const auto oldSize = window_->size();
    for (const auto &language : {QStringLiteral("zh-CN"), QStringLiteral("en"),
                                 QStringLiteral("zh-TW")}) {
      desktop_->setLanguage(language);
      for (const auto &size : {QSize(1600, 900), QSize(1280, 800)}) {
        window_->resize(size);
        QTest::qWait(100);
        auto *pane = item("modelPane");
        auto *grid = item("modelGroundGrid");
        QVERIFY(pane && grid);
        const auto toolbarY = grid->mapToItem(pane, QPointF()).y();
        for (const auto *name : {"modelGroundGrid", "modelOriginAxes", "modelFocus", "modelFrameAll"}) {
          auto *button = item(name);
          QVERIFY2(button && button->isVisible(), name);
          const auto point = button->mapToItem(pane, QPointF());
          QVERIFY2(qAbs(point.y() - toolbarY) < 1, name);
          QVERIFY2(point.x() >= 0 && point.x() + button->width() <= pane->width() + 1, name);
        }
        auto *bar = item("modelAnimationBarHost");
        QVERIFY(bar);
        auto *timeline = item("modelAnimationBarHost");
        QVERIFY(timeline);
        timeline->setProperty("detailsVisible", false);
        QTest::qWait(60);
        const auto compactHeight = timeline->height();
        auto *startLabel = timeline->findChild<QQuickItem *>("animStart");
        QVERIFY(startLabel);
        QVERIFY(!startLabel->isVisible());
        for (const auto *name : {"animPlay", "animSpeed", "animClip", "animRootOptions", "animRootLock"})
          QVERIFY2(item(name) && item(name)->isVisible(), name);
        auto *lock = item("animRootLock"), *arrow = item("animRootOptions");
        QCOMPARE(lock->parentItem(),arrow->parentItem());
        QVERIFY(qAbs(lock->y()-arrow->y()) < 1);
        QVERIFY(qAbs(arrow->x()-(lock->x()+lock->width())) < 1);
        const auto rootControlsPosition=lock->parentItem()->mapToItem(bar,QPointF());
        QVERIFY(rootControlsPosition.x() >= -1 && rootControlsPosition.x()+lock->parentItem()->width() <= bar->width()+1);
        QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,arrow->mapToScene(QPointF(arrow->width()/2,arrow->height()/2)).toPoint());
        QTRY_VERIFY(item("animRootBaseFirst")->isVisible());
        QCOMPARE(item("animRootBaseReference")->isEnabled(),session->rootLockInfo().value("referenceAvailable").toBool());
        QCOMPARE(item("animRootBaseFirst")->property("checked").toBool(),session->rootBase() == 0);
        QTest::keyClick(window_,Qt::Key_Escape);
        timeline->setProperty("detailsVisible", true);
        QTest::qWait(60);
        QVERIFY(timeline->height() > compactHeight);
        for (const auto *name : {"animControls", "animTime", "animScrubber", "animStart", "animEnd"}) {
          auto *control = item(name);
          QVERIFY2(control, name);
          const auto point = control->mapToItem(bar, QPointF(0, 0));
          QVERIFY2(point.x() >= -1 && point.y() >= -1 &&
                       point.x() + control->width() <= bar->width() + 1 &&
                       point.y() + control->height() <= bar->height() + 1,
                   name);
        }
        QVERIFY(item("animEnd")->property("text").toString().contains(
            QString::number(info.value("end").toDouble(), 'f', 3)));
        save("m07-animation-" + language + "-" + QString::number(size.width()));
        timeline->setProperty("detailsVisible", false);
      }
    }
    window_->resize(oldSize);
    desktop_->setLanguage(oldLanguage);
    QTest::qWait(80);
    QCOMPARE(session->time(), paused); // Pause freezes the presented time.
    // Seek clamps to the clip domain; step and clip switching keep state.
    session->seek(1e9);
    QCOMPARE(session->time(), info.value("end").toDouble());
    session->seek(-1.0);
    QCOMPARE(session->time(), info.value("start").toDouble());
    session->seek(paused);
    session->stepFrame(1);
    QVERIFY(session->time() > info.value("start").toDouble());
    if (session->clips().size() > 1) {
      const auto before = session->clipIndex();
      session->setClipIndex(before == 0 ? 1 : 0);
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(), 10000);
      QVERIFY(session->clipIndex() != before);
      QCOMPARE(session->time(), session->clipInfo().value("start").toDouble());
    }
    session->setSpeed(2.0);
    QCOMPARE(session->speed(), 2.0);
    session->setLoop(false);
    QVERIFY(!session->loop());
    // The viewport space key toggles playback for animated documents.
    auto *viewport = item("modelViewport");
    QVERIFY(viewport);
    viewport->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Space);
    QVERIFY2(session->playing(), QJsonDocument(QJsonObject{
        {"time", session->time()}, {"clip", QJsonObject::fromVariantMap(session->clipInfo())},
        {"viewport_focus", viewport->hasActiveFocus()}, {"speed", session->speed()},
        {"loop", session->loop()}}).toJson(QJsonDocument::Compact).constData());
    QTest::keyClick(window_, Qt::Key_Space);
    QVERIFY(!session->playing());
    // Frame never mutates source data: reopening yields the same digest.
    const auto firstDigest = session->info().value("sha256").toString();
    desktop_->clearAsset();
    desktop_->openPath(sample.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable(), 20000);
    QCOMPARE(session->info().value("sha256").toString(), firstDigest);
    desktop_->clearAsset();
    QCoreApplication::processEvents();
    QCOMPARE(qmlWarnings.count(), 0);
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelPsaSessionReferenceMemory() {
    try {
    // M07 session reference memory + per-PSA companion auto-match:
    // one explicit PSK choice is retried for every later PSA in this
    // process; each file re-verifies compatibility and rejects with a
    // warning instead of silently applying a wrong skeleton. Companions
    // are discovered per file (same dir, same base name) and never
    // inherited from the previous file.
    const auto sampleA =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_SAMPLE"));
    const auto reference =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_REFERENCE"));
    if (!sampleA.exists() || !reference.exists() ||
        sampleA.suffix().compare("psa", Qt::CaseInsensitive) != 0) {
      QSKIP("Set FORMAVIEW_ANIMATION_SAMPLE (PSA) and "
            "FORMAVIEW_ANIMATION_REFERENCE (PSK)");
      return;
    }
    const auto sampleB =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_PSA_B"));
    const auto incompatible =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_PSA_INCOMPATIBLE"));
    const auto companionA =
        QFileInfo(sampleA.dir().filePath(sampleA.completeBaseName() + ".config"));
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] {
      session->setAnimationReference(QString());
      desktop_->clearAsset();
    });
    // Reopening the same file keeps path()/inspectable() true with the
    // previous document, and the busy window can live entirely inside one
    // event-processing burst: count documentChanged landings instead.
    QSignalSpy documentLoaded(session, &ModelSession::documentChanged);
    const auto openAndWait = [&](const QFileInfo &file) {
      const auto before = documentLoaded.count();
      desktop_->openPath(file.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(
          documentLoaded.count() > before && !session->busy() &&
              (session->inspectable() || !session->error().isEmpty()),
          20000);
      QVERIFY2(session->inspectable(),
               qPrintable(session->error() + session->frameError()));
      QVERIFY(session->animated());
    };
    const auto paired = [&] {
      return session->info().value("referencePath").toString();
    };
    const auto companion = [&] {
      return session->info().value("companionPath").toString();
    };
    const auto rejected = [&] {
      return session->info().value("referenceRejected").toBool();
    };

    // 1. First open without a session reference: unpaired raw preview. A
    // discovered companion cannot apply without a reference and says so.
    openAndWait(sampleA);
    QVERIFY(paired().isEmpty());
    QVERIFY(!rejected());
    if (companionA.exists())
      QVERIFY(session->warnings().join('|').contains("NOT applied", Qt::CaseInsensitive));

    // 2. One explicit choice pairs A and applies A's own companion
    // automatically (no manual companion selection).
    session->setAnimationReference(reference.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 20000);
    QVERIFY2(session->inspectable(), qPrintable(session->error()));
    QCOMPARE(paired(), reference.absoluteFilePath());
    QCOMPARE(companion(),
             companionA.exists() ? companionA.absoluteFilePath() : QString{});

    // 3. Same-folder PSA B reuses the session reference and applies B's own
    // companion - never A's.
    if (sampleB.exists() && sampleB.isDir() == false &&
        sampleB.suffix().compare("psa", Qt::CaseInsensitive) == 0) {
      openAndWait(sampleB);
      QCOMPARE(paired(), reference.absoluteFilePath());
      const auto companionB =
          QFileInfo(sampleB.dir().filePath(sampleB.completeBaseName() + ".config"));
      QCOMPARE(companion(),
               companionB.exists() ? companionB.absoluteFilePath() : QString{});
      if (companionA.exists() && companionB.exists())
        QVERIFY(companion() != companionA.absoluteFilePath() ||
                sampleA.absoluteFilePath() == sampleB.absoluteFilePath());

      // 4. Back to A: still paired with A's companion.
      openAndWait(sampleA);
      QCOMPARE(paired(), reference.absoluteFilePath());
      QCOMPARE(companion(),
               companionA.exists() ? companionA.absoluteFilePath() : QString{});
    }

    // 5. An incompatible PSA warns, stays unpaired and previewable, and
    // does not poison the session for compatible files.
    if (incompatible.exists() &&
        incompatible.suffix().compare("psa", Qt::CaseInsensitive) == 0) {
      openAndWait(incompatible);
      QVERIFY(paired().isEmpty());
      QVERIFY(rejected());
      QVERIFY(!session->info().value("referenceRejectReason").toString().isEmpty());
      QVERIFY(session->warnings().join('|').contains("NOT applied", Qt::CaseInsensitive));
      openAndWait(sampleA);
      QCOMPARE(paired(), reference.absoluteFilePath());
      QVERIFY(!rejected());
    }

    // 5b. An invalid companion (not a track config) only disables the
    // config with a warning; the verified pairing itself stays applied.
    {
      // A binary non-config file (the PSA itself) must fail companion
      // parsing; a key=value .props.txt without [RemoveTracks] is a valid
      // empty config, so it does not count as invalid here.
      if (true) {
        const auto referenceBefore = paired();
        session->setAnimationCompanion(sampleA.absoluteFilePath());
        QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 20000);
        QVERIFY2(session->inspectable(), qPrintable(session->error()));
        QCOMPARE(paired(), referenceBefore);
        QVERIFY(companion().isEmpty());
        QVERIFY(session->warnings().join('|')
                    .contains("Track config NOT applied", Qt::CaseInsensitive));
        // Back to the per-file auto companion on the next open.
        openAndWait(sampleA);
        QCOMPARE(companion(),
                 companionA.exists() ? companionA.absoluteFilePath()
                                     : QString{});
      }
    }

    // 5c. An externally deleted reference is detected on the next open:
    // every open re-reads and re-verifies the inputs, so a stale pairing is
    // never reused. Uses a private copy; the read-only source stays intact.
    {
      const auto temporary = QFileInfo(
          root_ + "/session-reference-copy.psk");
      QFile::copy(reference.absoluteFilePath(), temporary.absoluteFilePath());
      session->setAnimationReference(temporary.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 20000);
      QVERIFY2(session->inspectable(), qPrintable(session->error()));
      QCOMPARE(paired(), temporary.absoluteFilePath());
      QFile::remove(temporary.absoluteFilePath());
      openAndWait(sampleA);
      QVERIFY(paired().isEmpty());
      QVERIFY(rejected());
      // An explicit new choice restores the session for the remaining steps.
      session->setAnimationReference(reference.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 20000);
      QVERIFY2(session->inspectable(), qPrintable(session->error()));
      QCOMPARE(paired(), reference.absoluteFilePath());
    }

    // 6. A non-PSA asset in between does not disturb the session memory.
    const auto fbx = QFileInfo(
        requireFixture("FORMAVIEW_ANIMATION_FBX"));
    if (fbx.exists()) {
      desktop_->openPath(fbx.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(session->path().isEmpty() ||
                               !session->busy(), 20000);
      openAndWait(sampleA);
      QCOMPARE(paired(), reference.absoluteFilePath());
    }

    // 7. Explicit clear also forgets the session memory: the next open is
    // unpaired and does not silently re-apply the reference.
    session->setAnimationReference(QString());
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 20000);
    QVERIFY2(session->inspectable(), qPrintable(session->error()));
    QVERIFY(paired().isEmpty());
    QVERIFY(!rejected());
    openAndWait(sampleA);
    QVERIFY(paired().isEmpty());
    QVERIFY(!rejected());
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelRootLockPlayback() {
    try {
    // M07 root lock product flow: toggle locks the root (translation/rotation
    // from the base, scale kept), off restores the source pose at the same
    // time, bases switch, reference base only with verified pairing, and the
    // session memory/pairing integration still holds.
    const auto sample =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_SAMPLE"));
    if (!sample.exists() ||
        sample.suffix().compare("psa", Qt::CaseInsensitive) != 0) {
      QSKIP("Set FORMAVIEW_ANIMATION_SAMPLE to a real PSA");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] {
      session->setRootLock(false);
      session->setAnimationReference(QString());
      desktop_->clearAsset();
    });
    const auto openAndWait = [&](const QFileInfo &file) {
      QSignalSpy documentLoaded(session, &ModelSession::documentChanged);
      const auto before = documentLoaded.count();
      desktop_->openPath(file.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(
          documentLoaded.count() > before && !session->busy() &&
              (session->inspectable() || !session->error().isEmpty()),
          20000);
      QVERIFY2(session->inspectable(),
               qPrintable(session->error() + session->frameError()));
    };
    openAndWait(sample);
    const auto candidates = session->rootCandidates();
    QVERIFY(!candidates.isEmpty());

    // Unpaired: reference base unavailable, auto-falls back / refuses.
    QVERIFY(!session->rootLockInfo().value("referenceAvailable").toBool());
    session->setRootBase(1);
    QCOMPARE(session->rootBase(), 0);

    // Enable first-frame lock: the frame must differ from the unlocked one
    // for a root-motion clip, and the status reports locked.
    if (candidates.size() > 1) {
      QVERIFY(!session->rootLockInfo().value("on").toBool());
      session->setRootIndex(
          candidates.front().toMap().value("index").toInt());
    }
    session->seek(session->clipInfo().value("end").toDouble() * 0.5);
    const auto unlocked = session->frame();
    QVERIFY(unlocked);
    session->setRootLock(true);
    QVERIFY(session->rootLockInfo().value("on").toBool());
    QCOMPARE(session->rootLockInfo().value("status").toString(),
             QStringLiteral("locked"));
    const auto locked = session->frame();
    QVERIFY(locked && locked->revision > unlocked->revision);

    // Zero base: root local translation becomes ~zero relative to the pose
    // origin, so the locked pose differs from the first-frame lock.
    session->setRootBase(2);
    QCOMPARE(session->rootBase(), 2);
    const auto zero = session->frame();
    QVERIFY(zero && zero->revision > locked->revision);

    // Off restores the source at the same time: equals the pre-lock frame.
    session->setRootLock(false);
    const auto restored = session->frame();
    QVERIFY(restored);
    QCOMPARE(restored->vertices.size(), unlocked->vertices.size());

    // Paired: reference base becomes available.
    const auto reference =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_REFERENCE", true));
    if (reference.exists()) {
      session->setAnimationReference(reference.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 20000);
      QVERIFY2(session->inspectable(), qPrintable(session->error()));
      QVERIFY(session->rootLockInfo().value("referenceAvailable").toBool());
      session->setRootBase(1);
      QCOMPARE(session->rootBase(), 1);
      session->setRootLock(true);
      QCOMPARE(session->rootLockInfo().value("base").toString(),
               QStringLiteral("reference"));
      session->setRootLock(false);
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelRootLockDegenerateHosts() {
    // P2 review edge case: root lock must not guess a TRS decomposition.
    // lockRootLocal faithfully locks only clean orthogonal positive-scale
    // transforms (base rotation/translation, source per-axis scale). A
    // mirrored, sheared or degenerate source or base must return the source
    // unchanged, so the animation keeps its true motion instead of a
    // corrupted mirror/shear lock.
    const auto toMatrix = [](const QMatrix4x4 &q) {
      formaview::Matrix4 m{};
      for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
          m[static_cast<std::size_t>(r * 4 + c)] = q(r, c);
      return m;
    };
    const auto maxDiff = [](const formaview::Matrix4 &a,
                            const formaview::Matrix4 &b) {
      double worst = 0;
      for (std::size_t i = 0; i < 16; ++i)
        if (std::abs(a[i] - b[i]) > worst)
          worst = std::abs(a[i] - b[i]);
      return worst;
    };
    const auto columnLength = [](const formaview::Matrix4 &m, int column) {
      return std::hypot(m[static_cast<std::size_t>(column)],
                        m[static_cast<std::size_t>(4 + column)],
                        m[static_cast<std::size_t>(8 + column)]);
    };
    QMatrix4x4 baseQ;
    baseQ.translate(3, 4, 5);
    baseQ.rotate(30.f, 0.f, 0.f, 1.f);
    baseQ.scale(2.f, 2.f, 2.f);
    const auto base = toMatrix(baseQ);

    // Clean positive-scale source: the lock applies - base translation with
    // the source's per-axis scale magnitudes.
    QMatrix4x4 cleanQ;
    cleanQ.translate(-1, 2, 0.5f);
    cleanQ.rotate(77.f, 0.f, 1.f, 0.f);
    cleanQ.scale(3.f, 1.f, 1.5f);
    const auto clean = toMatrix(cleanQ);
    const auto lockedClean = lockRootLocal(clean, base);
    QVERIFY(maxDiff(lockedClean, clean) > 1e-3);
    for (int column = 0; column < 3; ++column)
      QVERIFY(std::abs(columnLength(lockedClean, column) -
                       columnLength(clean, column)) <= 1e-9);
    QVERIFY(std::abs(lockedClean[3] - base[3]) <= 1e-9);
    QVERIFY(std::abs(lockedClean[7] - base[7]) <= 1e-9);
    QVERIFY(std::abs(lockedClean[11] - base[11]) <= 1e-9);

    // Mirrored source (negative X scale): refuse - keep the source.
    QMatrix4x4 mirrorQ;
    mirrorQ.rotate(15.f, 0.f, 0.f, 1.f);
    mirrorQ.scale(-2.f, 2.f, 2.f);
    const auto mirror = toMatrix(mirrorQ);
    QVERIFY(maxDiff(lockRootLocal(mirror, base), mirror) <= 1e-12);

    // Sheared source (non-orthogonal columns): refuse - keep the source.
    formaview::Matrix4 shear{};
    shear[0] = 1;
    shear[4] = 0.4; // column 0 gains a Y component: not orthogonal.
    shear[5] = 1;
    shear[10] = 1;
    shear[15] = 1;
    shear[3] = 1;
    shear[7] = -2;
    shear[11] = 0.5;
    QVERIFY(maxDiff(lockRootLocal(shear, base), shear) <= 1e-12);

    // Zero-scale source column: refuse - keep the source.
    formaview::Matrix4 zeroSource{};
    zeroSource[0] = 2;
    zeroSource[5] = 0;
    zeroSource[10] = 1;
    zeroSource[15] = 1;
    zeroSource[3] = 4;
    QVERIFY(maxDiff(lockRootLocal(zeroSource, base), zeroSource) <= 1e-12);

    // Degenerate base (zero column): refuse - keep the source.
    formaview::Matrix4 degenerateBase{};
    degenerateBase[0] = 0;
    degenerateBase[5] = 1;
    degenerateBase[10] = 1;
    degenerateBase[15] = 1;
    QVERIFY(maxDiff(lockRootLocal(clean, degenerateBase), clean) <= 1e-12);
  }
  void modelGltfAnimationPlayback() {
    try {
    // M07 native glTF animation: a glTF/GLB whose own clips drive its own
    // skinned meshes previews with the standard animation bar — playback,
    // seek, root lock and the UV inspection page — without any external
    // attach, mapping or mutation of the file's bind data.
    const auto sample = QFileInfo(
        requireFixture("FORMAVIEW_GLTF_ANIMATION_SAMPLE"));
    if (!sample.exists() ||
        sample.suffix().compare("gltf", Qt::CaseInsensitive) != 0 &&
            sample.suffix().compare("glb", Qt::CaseInsensitive) != 0) {
      QSKIP("Set FORMAVIEW_GLTF_ANIMATION_SAMPLE to an animated glTF/GLB");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] {
      session->setRootLock(false);
      session->setMode(0);
      desktop_->clearAsset();
    });
    QSignalSpy documentLoaded(session, &ModelSession::documentChanged);
    const auto before = documentLoaded.count();
    desktop_->openPath(sample.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(
        documentLoaded.count() > before && !session->busy() &&
            (session->inspectable() || !session->error().isEmpty()),
        60000);
    QVERIFY2(session->inspectable(),
             qPrintable(session->error() + session->frameError()));
    QVERIFY(session->animated());
    // Native clips are self-contained: no external attach is offered.
    QVERIFY(!session->canAttachExternalAnimation());
    QVERIFY(!session->externalInfo().value("driven").toBool());
    QVERIFY(session->clips().size() >= 1);
    const auto clip = session->clipInfo();
    QVERIFY(clip.value("end").toDouble() > clip.value("start").toDouble());
    QVERIFY(clip.value("fps").toDouble() > 0);
    const auto hasMesh = [&] {
      const auto pose = session->frame();
      const auto mesh = pose && pose->geometry ? pose->geometry : pose;
      return mesh && !mesh->vertices.empty();
    };
    QTRY_VERIFY_WITH_TIMEOUT(
        hasMesh() &&
            session->frameError().isEmpty(),
        30000);

    // Animated geometry, not just state: the mid-clip pose must differ from
    // the first-frame pose on real motion clips.
    const auto poseDelta =
        [](const std::shared_ptr<const formaview::render::Frame> &a,
           const std::shared_ptr<const formaview::render::Frame> &b) {
          if (a && b && (a->geometry || b->geometry)) {
            if (a->geometry != b->geometry || a->palette.empty() || a->palette.size() != b->palette.size())
              return -1.0;
            double delta = 0;
            for (size_t i = 0; i < a->palette.size(); ++i)
              delta = std::max(delta, std::abs(double(a->palette[i]) - b->palette[i]));
            return delta;
          }
          if (!a || !b || a->vertices.size() != b->vertices.size() ||
              a->vertices.empty())
            return -1.0;
          double delta = 0;
          for (std::size_t i = 0; i < a->vertices.size(); ++i) {
            const auto &va = a->vertices[i];
            const auto &vb = b->vertices[i];
            delta = std::max({delta, std::abs(double(va.x) - double(vb.x)),
                              std::abs(double(va.y) - double(vb.y)),
                              std::abs(double(va.z) - double(vb.z))});
          }
          return delta;
        };
    auto *view = qobject_cast<ModelView *>(item("modelViewport"));
    QVERIFY(view && view->isVisible());
    // Read only the viewport, so advancing timeline labels cannot pass this test.
    const auto capture = [&]() -> QImage {
      auto shot = view->grabToImage(QSize(400, 300));
      if (!shot) return {};
      QSignalSpy ready(shot.data(), &QQuickItemGrabResult::ready);
      if (shot->image().isNull() && !ready.wait(10000)) return {};
      return shot->image().convertToFormat(QImage::Format_RGB32);
    };
    QTRY_VERIFY_WITH_TIMEOUT(view->isPresented(session->frame()), 30000);
    const auto firstFrame = session->frame();
    const auto firstImage = capture();
    QVERIFY(!firstImage.isNull());
    session->seek(clip.value("start").toDouble() +
                  (clip.value("end").toDouble() - clip.value("start").toDouble()) *
                      0.5);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > firstFrame->revision,
                             30000);
    QVERIFY2(session->frameError().isEmpty(),
             qPrintable(session->frameError()));
    QTRY_VERIFY_WITH_TIMEOUT(view->isPresented(session->frame()), 30000);
    const auto midFrame = session->frame();
    QVERIFY2(poseDelta(firstFrame, midFrame) > 0.005,
             qPrintable(QString("Mid-clip pose matches the first frame: %1")
                            .arg(poseDelta(firstFrame, midFrame))));

    const auto midImage = capture();
    QVERIFY(!midImage.isNull() && midImage.size() == firstImage.size());
    int changedPixels = 0;
    for (int y = 0; y < firstImage.height(); ++y) {
      for (int x = 0; x < firstImage.width(); ++x) {
        const auto a = firstImage.pixel(x, y), b = midImage.pixel(x, y);
        if (std::max({std::abs(qRed(a)-qRed(b)), std::abs(qGreen(a)-qGreen(b)),
                      std::abs(qBlue(a)-qBlue(b))}) > 4) ++changedPixels;
      }
    }
    qInfo() << "glTF pose viewport pixels changed" << changedPixels << "of" << midImage.width()*midImage.height()
            << "GPU palette floats" << midFrame->palette.size();
    QVERIFY(changedPixels > 16);
    // Root lock on the native node domain: status, rebuilt frame and exact
    // restore at the same time. Root-motion-free models lock without moving
    // vertices; the restore comparison stays exact either way.
    const auto candidates = session->rootCandidates();
    QVERIFY(!candidates.isEmpty());
    if (candidates.size() > 1)
      session->setRootIndex(candidates.front().toMap().value("index").toInt());
    session->setRootLock(true);
    QCOMPARE(session->rootLockInfo().value("status").toString(),
             QStringLiteral("locked"));
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > midFrame->revision,
                             30000);
    const auto lockedFrame = session->frame();
    const auto lockDelta = poseDelta(midFrame, lockedFrame);
    session->setRootLock(false);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > lockedFrame->revision,
                             30000);
    QCOMPARE(poseDelta(midFrame, session->frame()), 0.0);
    qInfo() << "gltf root lock pose delta" << lockDelta
            << "root" << session->rootLockInfo().value("rootName").toString();

    // Playback publishes advancing frames on the async skinning path.
    session->setSpeed(1.0);
    session->setLoop(true);
    const auto revisionBefore = session->frame()->revision;
    session->togglePlay();
    QVERIFY(session->playing());
    for (int i = 0; i < 30 && session->playing(); ++i)
      QTest::qWait(25);
    if (session->playing())
      session->togglePlay();
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revisionBefore,
                             30000);
    QVERIFY2(session->frameError().isEmpty(),
             qPrintable(session->frameError()));

    // The UV inspection page keeps source UVs while the 3D pose animates.
    session->setMode(1);
    QTRY_VERIFY_WITH_TIMEOUT(hasMesh(),
                             30000);
    QVERIFY2(session->frameError().isEmpty(),
             qPrintable(session->frameError()));
    session->setMode(0);
    QTRY_VERIFY_WITH_TIMEOUT(hasMesh(),
                             30000);
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelGltfAnimationVariants() {
    try {
    // M07 glTF variant matrix (handmade minimal samples): animation-only
    // skeleton preview, skins without inverse bind matrices, cubic-spline
    // and step interpolation semantics, and morph-weight channels that must
    // stay explicitly unsupported while sibling TRS channels still drive.
    const QDir variants(
        requireFixture("FORMAVIEW_GLTF_VARIANTS_DIR"));
    if (!variants.exists()) {
      QSKIP("Set FORMAVIEW_GLTF_VARIANTS_DIR to the handmade glTF samples");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    const auto openAndWait = [&](const QString &name) {
      QSignalSpy documentLoaded(session, &ModelSession::documentChanged);
      const auto before = documentLoaded.count();
      desktop_->openPath(variants.filePath(name));
      QTRY_VERIFY_WITH_TIMEOUT(
          documentLoaded.count() > before && !session->busy() &&
              (session->inspectable() || !session->error().isEmpty()),
          20000);
      QVERIFY2(session->inspectable(),
               qPrintable(name + ": " + session->error()));
    };
    const auto maxVertexDelta =
        [](const std::shared_ptr<const formaview::render::Frame> &a,
           const std::shared_ptr<const formaview::render::Frame> &b) {
          if (!a || !b || a->vertices.size() != b->vertices.size() ||
              a->vertices.empty())
            return -1.0;
          double delta = 0;
          for (std::size_t i = 0; i < a->vertices.size(); ++i) {
            const auto &va = a->vertices[i];
            const auto &vb = b->vertices[i];
            delta = std::max({delta,
                              std::abs(double(va.x) - double(vb.x)),
                              std::abs(double(va.y) - double(vb.y)),
                              std::abs(double(va.z) - double(vb.z))});
          }
          return delta;
        };

    // Animation-only: no meshes, skeleton-line preview with native clips.
    openAndWait("anim-only.gltf");
    QVERIFY(session->animated());
    QVERIFY(session->clips().size() == 1);
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame() && !session->frame()->vertices.empty(),
        20000);
    const auto animOnlyStart = session->frame();
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame()->revision > animOnlyStart->revision, 20000);
    QVERIFY2(maxVertexDelta(animOnlyStart, session->frame()) > 0.001,
             "animation-only skeleton lines must follow the clip");

    // No inverse bind matrices: identity bind, skinning still applies.
    openAndWait("no-ibm.gltf");
    QVERIFY(session->animated());
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame() && !session->frame()->vertices.empty(),
        20000);
    const auto ibmStart = session->frame();
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > ibmStart->revision,
                             20000);
    QVERIFY2(maxVertexDelta(ibmStart, session->frame()) > 0.001,
             "identity-bind skinning must follow the bone");

    // Cubic spline: evaluates without errors and produces motion.
    openAndWait("cubic.gltf");
    QVERIFY(session->animated());
    const auto cubicStart = session->frame();
    QVERIFY(cubicStart);
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > cubicStart->revision,
                             20000);
    QVERIFY2(session->frameError().isEmpty(),
             qPrintable(session->frameError()));
    QVERIFY(maxVertexDelta(cubicStart, session->frame()) > 0.001);

    // Step: between two keys the pose equals the earlier key exactly; at
    // the next key it changes (no interpolation).
    openAndWait("step.gltf");
    QVERIFY(session->animated());
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame() && session->frame()->vertices.size() > 0, 20000);
    const auto stepAtKey = session->frame();
    session->seek(1.5);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > stepAtKey->revision,
                             20000);
    QCOMPARE(maxVertexDelta(stepAtKey, session->frame()), 0.0);
    const auto stepMid = session->frame();
    session->seek(2.0);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > stepMid->revision,
                             20000);
    QVERIFY2(maxVertexDelta(stepMid, session->frame()) > 0.001,
             "the next STEP key must change the pose");

    // Morph weights channel: SUPPORTED since 2026-10-23 (linear weights on a
    // mesh node drive the preview); no unsupported-path warning remains, and
    // the weights themselves must animate the mesh.
    openAndWait("morph.gltf");
    QVERIFY(session->animated());
    QVERIFY2(!session->warnings().join(';').contains(
                 "Unsupported animation path"),
             qPrintable(session->warnings().join(';')));
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame() && !session->frame()->vertices.empty(), 20000);
    const auto morphStart = session->frame();
    QVERIFY(morphStart);
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > morphStart->revision,
                             20000);
    QVERIFY(maxVertexDelta(morphStart, session->frame()) > 0.001);
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelAnimationEdgeMatrix() {
    try {
    // M07 edge-case matrix (Blender-made samples, self-authored): multiple
    // skeleton roots, helper (non-bone) parents carrying motion, rigid
    // node-animated meshes without skins, fully disjoint external skeletons
    // refused, and multi-skin glTF driven natively.
    const QDir samples(requireFixture("FORMAVIEW_EDGE_SAMPLES_DIR"));
    if (!samples.exists()) {
      QSKIP("Set FORMAVIEW_EDGE_SAMPLES_DIR to the Blender-made samples");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] {
      if (session->externalInfo().value("driven").toBool())
        session->detachExternalAnimation();
      desktop_->clearAsset();
    });
    const auto openAndWait = [&](const QString &name) {
      QSignalSpy documentLoaded(session, &ModelSession::documentChanged);
      const auto before = documentLoaded.count();
      desktop_->openPath(samples.filePath(name));
      QTRY_VERIFY_WITH_TIMEOUT(
          documentLoaded.count() > before && !session->busy() &&
              (session->inspectable() || !session->error().isEmpty()),
          20000);
      QVERIFY2(session->inspectable(),
               qPrintable(name + ": " + session->error()));
    };
    const auto maxVertexDelta =
        [](const std::shared_ptr<const formaview::render::Frame> &a,
           const std::shared_ptr<const formaview::render::Frame> &b) {
          if (!a || !b || a->vertices.size() != b->vertices.size() ||
              a->vertices.empty())
            return -1.0;
          double delta = 0;
          for (std::size_t i = 0; i < a->vertices.size(); ++i) {
            const auto &va = a->vertices[i];
            const auto &vb = b->vertices[i];
            delta = std::max({delta,
                              std::abs(double(va.x) - double(vb.x)),
                              std::abs(double(va.y) - double(vb.y)),
                              std::abs(double(va.z) - double(vb.z))});
          }
          return delta;
        };

    // Rigid node animation: a skinned-less mesh must follow its node.
    openAndWait("rigid.gltf");
    QVERIFY(session->animated());
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame() && !session->frame()->vertices.empty(), 20000);
    const auto rigidStart = session->frame();
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > rigidStart->revision,
                             20000);
    QVERIFY2(maxVertexDelta(rigidStart, session->frame()) > 0.001,
             "rigid node-animated mesh must move with its node");

    // Multi-skin glTF, natively animated: both meshes skin, and both
    // weighted root chains appear as lock candidates.
    openAndWait("multi-skin.gltf");
    QVERIFY(session->animated());
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame() && !session->frame()->vertices.empty(), 20000);
    const auto multiSkinStart = session->frame();
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame()->revision > multiSkinStart->revision, 20000);
    QVERIFY2(maxVertexDelta(multiSkinStart, session->frame()) > 0.001,
             "multi-skin meshes must follow their clips");
    const auto candidates = session->rootCandidates();
    QVERIFY2(candidates.size() >= 2,
             qPrintable(QString("expected multiple weighted roots, got %1")
                        .arg(candidates.size())));
    session->setRootIndex(candidates.front().toMap().value("index").toInt());
    session->setRootLock(true);
    QCOMPARE(session->rootLockInfo().value("status").toString(),
             QStringLiteral("locked"));
    session->setRootLock(false);

    // Helper (non-bone) parent carrying motion: self-drive stays verified
    // through the full node domain and the helper's animation shows.
    openAndWait("helper-parent.fbx");
    QVERIFY(session->canAttachExternalAnimation());
    session->attachExternalAnimation(samples.filePath("helper-parent.fbx"));
    QTRY_VERIFY_WITH_TIMEOUT((!session->externalBusy() && session->externalInfo().value("driven").toBool()) ||
                                !session->externalInfo()
                                     .value("notice")
                                     .toString()
                                     .isEmpty(),
                             30000);
    QCOMPARE(session->externalInfo().value("status").toString(),
             QStringLiteral("verified"));
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame() && !session->frame()->vertices.empty(), 30000);
    const auto helperStart = session->frame();
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame()->revision > helperStart->revision, 30000);
    QVERIFY2(maxVertexDelta(helperStart, session->frame()) > 0.001,
             "helper-parent animation must reach the skinned mesh");

    // Disjoint external skeleton: the drive is refused with a reason, and
    // the target document stays inspectable and un-driven.
    openAndWait("pair-target.fbx");
    QVERIFY(session->canAttachExternalAnimation());
    session->attachExternalAnimation(
        samples.filePath("pair-external-unmapped.fbx"));
    QTRY_VERIFY_WITH_TIMEOUT(
        !session->externalBusy() &&
            !session->externalInfo().value("status").toString().isEmpty(),
        30000);
    QCOMPARE(session->externalInfo().value("status").toString(),
             QStringLiteral("refused"));
    QVERIFY(!session->externalInfo().value("driven").toBool());
    QVERIFY2(!session->externalInfo().value("notice").toString().isEmpty(),
             "refusal must explain itself");
    QVERIFY(session->inspectable());

    // Multiple top-level armatures in one FBX: self-drive verifies and the
    // root lock operates on the weighted chain.
    openAndWait("multi-root.fbx");
    QVERIFY(session->canAttachExternalAnimation());
    session->attachExternalAnimation(samples.filePath("multi-root.fbx"));
    QTRY_VERIFY_WITH_TIMEOUT((!session->externalBusy() && session->externalInfo().value("driven").toBool()) ||
                                !session->externalInfo()
                                     .value("notice")
                                     .toString()
                                     .isEmpty(),
                             30000);
    QCOMPARE(session->externalInfo().value("status").toString(),
             QStringLiteral("verified"));
    QVERIFY(!session->rootCandidates().isEmpty());
    const auto multiRootStart = session->frame();
    QVERIFY(multiRootStart);
    session->seek(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(
        session->frame()->revision > multiRootStart->revision, 30000);
    QVERIFY(maxVertexDelta(multiRootStart, session->frame()) > 0.001);
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelFbxNativeAnimation() {
    try {
    const auto paths = requireFixture("FORMAVIEW_NATIVE_FBX_SAMPLES").split(';', Qt::SkipEmptyParts);
    QVERIFY2(!paths.empty(), "Set FORMAVIEW_NATIVE_FBX_SAMPLES to mesh+animation FBX files");
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    for (const auto &path : paths) {
      try {
      std::size_t nativeCount = 0;
      {
        const auto raw = formaview::skeletal::FbxDocument::read(std::filesystem::path(path.toStdWString()));
        qInfo() << "native FBX inventory" << path << "meshes" << raw.data().meshes.size()
                << "clips" << raw.data().clips.size() << "nodes" << raw.data().nodes.size();
        QVERIFY(!raw.data().meshes.empty());
        QVERIFY(!raw.data().clips.empty());
        nativeCount = raw.data().clips.size();
        const auto document = readModelDocument(path, {});
        QVERIFY2(document->animated(), qPrintable(path + " must automatically expose native clips"));
        QVERIFY(document->nativeAnimated);
        QVERIFY(!document->skeletonOnly);
        QVERIFY(document->gpuSkinDomain());
        QVERIFY(document->canAttachExternal());
        QCOMPARE(document->animationClips.size(), nativeCount);
        for (std::size_t c = 0; c < nativeCount; ++c) {
          QCOMPARE(document->animationClips[c].start, raw.data().clips[c].start);
          QCOMPARE(document->animationClips[c].end, raw.data().clips[c].end);
          for (double t : {raw.data().clips[c].start, (raw.data().clips[c].start+raw.data().clips[c].end)*.5}) {
            QCOMPARE(document->localAt(c,t), raw.evaluate(c,t).local);
            QCOMPARE(document->worldAt(c,t), raw.evaluate(c,t).world);
          }
        }
      }
      session->open(path);
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable(), 120000);
      QVERIFY(session->animated());
      QVERIFY(session->canAttachExternalAnimation());
      const auto nativeClips = session->clips();
      QCOMPARE(nativeClips.size(), qsizetype(nativeCount));
      const auto digest = session->sourceDataDigest();
      session->setRootLock(false);
      const int nativeClip = session->clipIndex();
      QVERIFY(session->canPlayAnimation());
      const auto clipInfo = nativeClips.at(nativeClip).toMap();
      const auto nativeTime = (clipInfo.value("start").toDouble() + clipInfo.value("end").toDouble()) * .5;
      const auto initialRevision = session->frame()->revision;
      session->seek(nativeTime);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > initialRevision &&
                               session->frame()->clip == nativeClip && session->frame()->seconds == nativeTime, 30000);
      const auto nativePose = session->frame();
      // An explicitly attached copy remains an external source after native clips.
      session->attachExternalAnimation(path);
      QTRY_VERIFY_WITH_TIMEOUT(!session->externalBusy(), 120000);
      QVERIFY2(session->externalInfo().value("driven").toBool(), qPrintable(session->externalInfo().value("notice").toString()));
      QCOMPARE(session->clips().size(), qsizetype(nativeCount*2));
      QCOMPARE(session->clipIndex(), int(nativeCount));
      for (qsizetype c=0; c<nativeClips.size(); ++c) {
        QCOMPARE(session->clips()[c], nativeClips[c]);
        QVERIFY(!session->clips()[c].toMap().contains("sourcePath"));
      }
      QCOMPARE(session->clips().last().toMap().value("sourcePath").toString(), path);
      QCOMPARE(session->sourceDataDigest(), digest);
      const auto attachedRevision = session->frame()->revision;
      session->setClipIndex(nativeClip);
      session->seek(nativeTime);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > attachedRevision && !session->preparing() &&
                               session->frame()->clip == nativeClip && session->frame()->seconds == nativeTime, 30000);
      QVERIFY(session->frameError().isEmpty());
      QCOMPARE(session->frame()->vertices.size(), nativePose->vertices.size());
      for (std::size_t v=0; v<nativePose->vertices.size(); ++v) {
        QCOMPARE(session->frame()->vertices[v].x, nativePose->vertices[v].x);
        QCOMPARE(session->frame()->vertices[v].y, nativePose->vertices[v].y);
        QCOMPARE(session->frame()->vertices[v].z, nativePose->vertices[v].z);
      }
      const auto roots = session->rootCandidates();
      QVERIFY(!roots.isEmpty());
      session->setRootIndex(roots.front().toMap().value("index").toInt());
      session->setRootLock(true);
      QVERIFY(session->rootLockInfo().value("rootMapped").toBool());
      QCOMPARE(session->rootLockInfo().value("status").toString(), QString("locked"));
      session->setRootLock(false);
      session->detachExternalAnimation();
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->animated() && !session->externalInfo().value("driven").toBool(), 120000);
      QCOMPARE(session->clips(), nativeClips);
      QCOMPARE(session->sourceDataDigest(), digest);
      session->clear();
      } catch (const std::exception &e) {
        QFAIL(qPrintable(path + ": " + QString::fromUtf8(e.what())));
      }
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }

  void modelExternalAnimationDrive() {
    try {
    // M07 external FBX animation driving a target FBX: the target keeps its
    // own skeleton/skin/bind data verbatim (digest asserted), the mapping is
    // name+chain based, playback publishes skinned frames, detach restores
    // the static model.
    const auto target =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_TARGET"));
    const auto external =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_EXTERNAL"));
    if (!target.exists() || !external.exists() ||
        target.suffix().compare("fbx", Qt::CaseInsensitive) != 0 ||
        external.suffix().compare("fbx", Qt::CaseInsensitive) != 0) {
      QSKIP("Set FORMAVIEW_ANIMATION_TARGET (skinned FBX) and "
            "FORMAVIEW_ANIMATION_EXTERNAL (animated FBX)");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] {
      if (session->externalInfo().value("driven").toBool())
        session->detachExternalAnimation();
      desktop_->clearAsset();
    });
    QSignalSpy documentLoaded(session, &ModelSession::documentChanged);
    const auto openAndWait = [&](const QFileInfo &file) {
      const auto before = documentLoaded.count();
      desktop_->openPath(file.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(
          documentLoaded.count() > before && !session->busy() &&
              (session->inspectable() || !session->error().isEmpty()),
          30000);
      QVERIFY2(session->inspectable(),
               qPrintable(session->error() + session->frameError()));
    };
    openAndWait(target);
    const auto expectedNative = formaview::skeletal::FbxDocument::read(std::filesystem::path(target.absoluteFilePath().toStdWString())).data().clips.size();
    const auto nativeClips = session->clips();
    QCOMPARE(nativeClips.size(), qsizetype(expectedNative));
    QCOMPARE(session->animated(), expectedNative > 0);
    QVERIFY(session->canAttachExternalAnimation());
    // Static skeletons can accept a clip before they have a playable timeline.
    QTRY_COMPARE(item("modelAnimationBarHost") != nullptr, session->hasPlayableAnimation());
    QTRY_VERIFY(item("animExternalAttach") &&
                item("animExternalAttach")->isVisible() &&
                item("animExternalAttach")->isEnabled());
    // Keep geometry checks independent from root-lock verification so each
    // regression still runs if the other one fails.
    const auto verifyExternalToolbar = [&]() {
    const auto oldLanguage = desktop_->language();
    const auto oldSize = window_->size();
    const auto restoreToolbar = qScopeGuard([&] {
      window_->resize(oldSize);
      desktop_->setLanguage(oldLanguage);
    });
    for (const auto &language : {QStringLiteral("zh-CN"), QStringLiteral("en"), QStringLiteral("zh-TW")}) {
      desktop_->setLanguage(language);
      for (const auto &size : {QSize(1600, 900), QSize(1280, 800)}) {
        window_->resize(size);
        QTest::qWait(80);
        auto *pane = item("modelPane");
        auto *attach = item("animExternalAttach");
        auto *lastTab = item("modelModeTab3");
        QVERIFY(pane && attach && lastTab);
        const auto position = attach->mapToItem(pane, QPointF());
        const auto tabPosition = lastTab->mapToItem(pane, QPointF());
        QVERIFY(position.x() >= tabPosition.x() + lastTab->width() - 1);
        for (const auto *name : {"modelGroundGrid", "modelOriginAxes", "modelFocus", "modelFrameAll", "modelCompareSkeleton"}) {
          auto *button = item(name);
          QVERIFY(button && button->isVisible());
          const auto point = button->mapToItem(pane, QPointF());
          QVERIFY(point.y() > position.y() + attach->height());
          QVERIFY(point.x() >= 0);
          QVERIFY2(point.x() + button->width() <= pane->width() + 1,
                   qPrintable(QString("%1 %2 window=%3 pane=%4 right=%5")
                       .arg(language, name).arg(size.width()).arg(pane->width()).arg(point.x() + button->width())));
          if (QString::fromLatin1(name) != "modelCompareSkeleton") {
            QVERIFY(button->property("text").toString().isEmpty());
            QVERIFY(!button->property("iconName").toString().isEmpty());
            QTRY_VERIFY(!button->property("hint").toString().isEmpty());
            QVERIFY(button->width() <= 33);
          }
        }
        save("external-toolbar-" + language + "-" + QString::number(size.width()));
      }
    }
    };
    verifyExternalToolbar();

    // Digest the target's skeleton/skin identity before the drive: palettes
    // (geometryToBone/bindWorld per bone) and per-point weights.
    const auto skinDigest = [&]() {
      QCryptographicHash hash(QCryptographicHash::Sha256);
      hash.addData(session->sourceDataDigest());
      // Serialize through the session info + a direct document walk via the
      // exposed QVariant surface: bindings(), bones(), influences per point.
      hash.addData(session->bindings().join('|').toUtf8());
      hash.addData(session->bones().join('|').toUtf8());
      for (const auto &meshName : session->meshes())
        hash.addData(meshName.toUtf8());
      for (const auto &influence : session->influences()) {
        const auto map = influence.toMap();
        hash.addData(map.value("bone").toString().toUtf8());
        hash.addData(QByteArray::number(map.value("weight").toDouble(), 'g', 17));
      }
      hash.addData(session->info().value("sha256").toString().toUtf8());
      return hash.result().toHex();
    };
    const auto before = skinDigest();

    session->attachExternalAnimation(external.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT((!session->externalBusy() && session->externalInfo().value("driven").toBool()) ||
                                 !session->externalInfo()
                                      .value("notice")
                                      .toString()
                                      .isEmpty(),
                             30000);
    const auto info = session->externalInfo();
    QVERIFY2(info.value("driven").toBool(),
             qPrintable(info.value("notice").toString()));
    QVERIFY(info.value("status").toString() == "verified" ||
            info.value("status").toString() == "trial");
    QVERIFY(session->clips().size() >= 1);
    QVERIFY(session->frame() && !session->frame()->vertices.empty());
    QTRY_VERIFY_WITH_TIMEOUT(item("animExternalAttach")->isEnabled(), 10000);

    // Play and confirm advancing frames.
    // Other cases deliberately leave speed=2 and loop=false. Isolate this
    // short clip's playback and await the asynchronous mesh publication.
    session->setSpeed(1.0);
    session->setLoop(true);
    const auto revisionBefore = session->frame()->revision;
    session->togglePlay();
    QVERIFY(session->playing());
    for (int i = 0; i < 30 && session->playing(); ++i)
      QTest::qWait(25);
    if (session->playing())
      session->togglePlay();
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revisionBefore ||
                                 !session->frameError().isEmpty(), 10000);
    QVERIFY2(session->frameError().isEmpty(), qPrintable(session->frameError()));
    QVERIFY2(session->frame()->revision > revisionBefore,
             qPrintable(QString("No frame: before=%1 after=%2 time=%3 root=%4 base=%5 on=%6")
                 .arg(revisionBefore).arg(session->frame()->revision).arg(session->time())
                 .arg(session->rootLockInfo().value("rootName").toString())
                 .arg(session->rootBase()).arg(session->rootLockOn())));

    // Target immutability: the whole bind/weight surface is unchanged.
    QCOMPARE(skinDigest(), before);

    // A second attach (same source) accumulates sources instead of hiding
    // the entry: the button stays visible and the clip list grows. A third
    // file queued IMMEDIATELY (multi-select semantics) also lands.
    const auto clipsBefore = session->clips().size();
    const auto external2 = QFileInfo(
        requireFixture("FORMAVIEW_ANIMATION_EXTERNAL2"));
    if (external2.exists()) {
      const auto secondClipCount = formaview::skeletal::FbxDocument::read(std::filesystem::path(external2.absoluteFilePath().toStdWString())).data().clips.size();
      const auto expectedClips = clipsBefore + (clipsBefore-nativeClips.size()) + qsizetype(secondClipCount);
      session->attachExternalAnimation(external.absoluteFilePath());
      session->attachExternalAnimation(external2.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(
          !session->busy() && !session->externalBusy() &&
              session->clips().size() == expectedClips,
          30000);
    } else {
      session->attachExternalAnimation(external.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && !session->externalBusy() &&
                                   session->clips().size() == clipsBefore + (clipsBefore-nativeClips.size()),
                               30000);
    }
    QVERIFY(item("animExternalAttach") && item("animExternalAttach")->isVisible());
    QVERIFY(item("animExternalAttach")->isEnabled());
    QCOMPARE(skinDigest(), before);

    // Verify visible geometry, not just the UI's lock status. Keep the
    // clock paused and compare the exact same source time with a fixed camera.
    {
      const auto source = formaview::skeletal::FbxDocument::read(
          std::filesystem::path(external.absoluteFilePath().toStdWString()));
      const auto targetDoc = readModelDocument(target.absoluteFilePath(), {});
      const auto sample = source.data().clips.front();
      const auto t = sample.start + (sample.end - sample.start) * 0.75;
      const auto first = source.evaluate(0, sample.start);
      const auto later = source.evaluate(0, t);
      for (std::size_t i = 0; i < source.data().nodes.size(); ++i) {
        const auto &node = source.data().nodes[i];
        if (i < 8) {
          double delta = 0;
          for (std::size_t e = 0; e < 16; ++e)
            delta = std::max(delta, std::abs(first.local[i][e] - later.local[i][e]));
          qInfo() << "root investigation source" << i
                  << QString::fromStdString(node.source.original_name)
                  << "parent" << (node.parent ? int(*node.parent) : -1)
                  << "bone" << node.bone << "local delta" << delta;
        }
      }
      for (int i = 0; i < std::min(8, int(targetDoc->nodes.size())); ++i)
        qInfo() << "root investigation target" << i
                << targetDoc->nodes[i].toMap().value("name")
                << "parent" << targetDoc->animNodeParents[i]
                << "bone" << targetDoc->nodes[i].toMap().value("bone");
      qInfo() << "root investigation candidates" << session->rootCandidates();
      QCOMPARE(session->rootCandidates().size(), 1);
      QCOMPARE(session->rootLockInfo().value("rootName").toString(), QStringLiteral("Trans"));
      QVERIFY(session->rootLockInfo().value("rootMapped").toBool());
      auto *view = qobject_cast<ModelView *>(item("modelViewport"));
      QVERIFY(view);
      view->orbit(0, 0); // Freeze camera to expose root motion in pixel comparisons.
      const auto camera = view->cameraState();
      const auto pixels = [&] {
        const auto image = captureWindow(window_);
        const auto scale = image.width() / double(window_->width());
        const auto point = view->mapToScene({});
        return image.copy(QRect(int(point.x()*scale), int(point.y()*scale),
                                int(view->width()*scale), int(view->height()*scale)));
      };
      session->setClipIndex(int(nativeClips.size()));
      QCOMPARE(session->clipInfo().value("name").toString(), QString::fromStdString(source.data().clips.front().source.original_name));
      session->setRootLock(false);
      session->setRootBase(0);
      auto revision = session->frame()->revision;
      session->seek(t);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revision, 10000);
      // Drain any prior frame and request t once more before taking baseline.
      QTest::qWait(300);
      revision = session->frame()->revision;
      session->seek(t);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revision, 10000);
      const auto unlocked = session->frame();
      QTest::qWait(80);
      auto *bar = item("modelAnimationBarHost");
      QVERIFY(bar);
      for (const auto *name : {"animExternalStatus", "animExternalRemove", "animScrubber", "animRootStatus"}) {
        auto *control = item(name);
        QVERIFY(control);
        const auto point = control->mapToItem(bar, QPointF());
        QVERIFY2(point.x() >= -1 && point.x() + control->width() <= bar->width() + 1, name);
      }
      const auto unlockedPixels = pixels();
      save("external-root-unlocked");
      revision = unlocked->revision;
      session->setRootLock(true);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revision, 10000);
      const auto locked = session->frame();
      QCOMPARE(locked->vertices.size(), unlocked->vertices.size());
      double maxDelta = 0;
      for (std::size_t i = 0; i < locked->vertices.size(); ++i) {
        const auto &a = unlocked->vertices[i];
        const auto &b = locked->vertices[i];
        maxDelta = std::max(maxDelta, double(QVector3D(a.x-b.x, a.y-b.y, a.z-b.z).length()));
      }
      qInfo() << "root investigation locked" << session->rootLockInfo()
              << "time" << t << "max vertex displacement" << maxDelta;
      QVERIFY2(maxDelta > 0.001, "Root lock must change real skinned model vertices at the same time");
      QTest::qWait(80);
      const auto lockedPixels = pixels();
      QVERIFY(unlockedPixels != lockedPixels);
      QCOMPARE(view->cameraState(), camera);
      save("external-root-locked");
      // An independent world-space correction from source matrices must
      // describe the locked mesh (all weighted bones share Trans here).
      const auto qmatrix = [](const formaview::Matrix4 &m) {
        QMatrix4x4 q;
        for (int r = 0; r < 4; ++r)
          for (int c = 0; c < 4; ++c)
            q(r, c) = float(m[std::size_t(r*4+c)]);
        return q;
      };
      const auto correction = qmatrix(first.world[1]) * qmatrix(later.world[1]).inverted();
      const auto inverseDisplay = targetDoc->displayBasis.inverted();
      double correctionError = 0;
      for (std::size_t i = 0; i < locked->vertices.size(); ++i) {
        const auto &a = unlocked->vertices[i];
        const auto &b = locked->vertices[i];
        const auto raw = inverseDisplay.map(QVector3D(a.x,a.y,a.z) * targetDoc->radius + targetDoc->center);
        const auto expected = (targetDoc->displayBasis.map(correction.map(raw)) - targetDoc->center) / targetDoc->radius;
        correctionError = std::max(correctionError, double((expected - QVector3D(b.x,b.y,b.z)).length()));
      }
      qInfo() << "root independent world correction max error" << correctionError;
      QVERIFY(correctionError < 0.00005);
      revision = locked->revision;
      session->setRootLock(false);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revision, 10000);
      const auto restored = session->frame();
      QCOMPARE(restored->vertices.size(), unlocked->vertices.size());
      for (std::size_t i = 0; i < restored->vertices.size(); ++i) {
        QCOMPARE(restored->vertices[i].x, unlocked->vertices[i].x);
        QCOMPARE(restored->vertices[i].y, unlocked->vertices[i].y);
        QCOMPARE(restored->vertices[i].z, unlocked->vertices[i].z);
      }
      QTest::qWait(80);
      QVERIFY(pixels() == unlockedPixels);
      save("external-root-restored");
      // Burst requests without pumping events guarantee a job is in flight.
      // The final paused state must eventually land, without a playback tick.
      revision = restored->revision;
      session->seek(sample.start);
      session->setRootLock(true);
      session->setRootBase(2);
      session->seek(t * 0.5);
      session->setRootBase(0);
      session->setRootLock(false);
      session->seek(t);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revision, 10000);
      const auto coalesced = session->frame();
      QCOMPARE(coalesced->vertices.size(), unlocked->vertices.size());
      for (std::size_t i = 0; i < coalesced->vertices.size(); ++i) {
        QCOMPARE(coalesced->vertices[i].x, unlocked->vertices[i].x);
        QCOMPARE(coalesced->vertices[i].y, unlocked->vertices[i].y);
        QCOMPARE(coalesced->vertices[i].z, unlocked->vertices[i].z);
      }
      evidence_["external_root_lock"] = QJsonObject{
          {"time", t}, {"root", session->rootLockInfo().value("rootName").toString()},
          {"rootMapped", session->rootLockInfo().value("rootMapped").toBool()},
          {"maxVertexDisplacement", maxDelta}, {"independentCorrectionMaxError", correctionError},
          {"sameCameraViewportPixelsChanged", unlockedPixels != lockedPixels},
          {"unlockRestoresAllVertices", true}, {"pausedBurstLandsLatestState", true}};
    }
    // Root lock is available on the externally driven FBX document.
    {
      const auto candidates = session->rootCandidates();
      QVERIFY(!candidates.isEmpty());
      if (candidates.size() > 1)
        session->setRootIndex(
            candidates.front().toMap().value("index").toInt());
      session->setRootLock(true);
      QTRY_VERIFY_WITH_TIMEOUT(
          session->rootLockInfo().value("on").toBool() &&
              session->rootLockInfo().value("status").toString() ==
                  QStringLiteral("locked"),
          10000);
      // The async frame pipeline still publishes after the lock toggle.
      const auto lockedRevision = session->frame()->revision;
      session->seek(session->clipInfo().value("end").toDouble() * 0.5);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > lockedRevision,
                               10000);
      QVERIFY(session->frameError().isEmpty());
      session->setRootLock(false);
    }

    // Detach restores the original native/static model document.
    session->detachExternalAnimation();
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy(), 30000);
    QTRY_VERIFY_WITH_TIMEOUT(session->animated() == (expectedNative > 0) &&
                                 session->canAttachExternalAnimation(),
                             30000);
    QCOMPARE(session->clips(), nativeClips);
    QCOMPARE(skinDigest(), before);
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelExternalAnimationMultiSelect() {
    try {
    // One multi-select dialog submits every file at once (ModelPane loops
    // attachExternalAnimation). None may be silently dropped: each file is
    // either applied or reported, and clips follow the selection order.
    const QFileInfo target(requireFixture("FORMAVIEW_PSK_TARGET"));
    const QFileInfo psa(requireFixture("FORMAVIEW_PSK_PSA"));
    if (!target.exists() || !psa.exists())
      QSKIP("Set FORMAVIEW_PSK_TARGET/PSA to real ActorX inputs");
    QStringList files;
    for (const auto &entry : psa.dir().entryInfoList({"*.psa"}, QDir::Files, QDir::Name))
      files.append(entry.absoluteFilePath());
    QVERIFY2(files.size() > 8, "Multi-select regression needs more than the concurrent job budget");
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(target.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable(), 30000);
    for (const auto &file : files)
      session->attachExternalAnimation(QUrl::fromLocalFile(file).toString());
    QVERIFY(session->externalBusy());
    QTRY_VERIFY_WITH_TIMEOUT(!session->externalBusy(), 600000);
    const auto info = session->externalInfo();
    qInfo().noquote() << "multi-select:" << files.size() << "files," << session->clips().size() << "clips";
    const auto failed = info.value("failedFiles").toStringList();
    QCOMPARE(info.value("requested").toInt(), files.size());
    QCOMPARE(info.value("applied").toInt() + failed.size(), files.size());
    QVERIFY2(info.value("applied").toInt() > 8, qPrintable(info.value("notice").toString()));
    for (const auto &name : failed)
      QVERIFY2(info.value("notice").toString().contains(name), qPrintable(name));
    QVERIFY(session->animated());
    QVERIFY(session->clips().size() >= info.value("applied").toInt());
    // Selection order: the first file's first sequence opens the clip list.
    const auto first = readModelDocument(files.front(), {}, target.absoluteFilePath(),
        psa.dir().filePath(QFileInfo(files.front()).completeBaseName() + ".config"));
    if (!failed.contains(QFileInfo(files.front()).fileName()))
      QCOMPARE(session->clips().front().toMap().value("name"), first->clips[0].toMap().value("name"));
    // FBX-target drive shares the queue but applies through its own holders.
    const QFileInfo fbxTarget(requireFixture("FORMAVIEW_ANIMATION_TARGET"));
    const QFileInfo fbxExternal(requireFixture("FORMAVIEW_ANIMATION_EXTERNAL"));
    if (!fbxTarget.exists() || !fbxExternal.exists())
      return;
    QStringList fbxFiles;
    for (const auto &entry : fbxExternal.dir().entryInfoList({"*.fbx"}, QDir::Files, QDir::Name))
      if (fbxFiles.size() < 12) fbxFiles.append(entry.absoluteFilePath());
    QVERIFY(fbxFiles.size() > 8);
    desktop_->openPath(fbxTarget.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable() && session->canAttachExternalAnimation(), 60000);
    for (const auto &file : fbxFiles)
      session->attachExternalAnimation(QUrl::fromLocalFile(file).toString());
    QTRY_VERIFY_WITH_TIMEOUT(!session->externalBusy(), 600000);
    const auto fbxInfo = session->externalInfo();
    qInfo().noquote() << "multi-select fbx:" << fbxFiles.size() << "files," << session->clips().size() << "clips";
    QCOMPARE(fbxInfo.value("requested").toInt(), fbxFiles.size());
    QCOMPARE(fbxInfo.value("applied").toInt() + fbxInfo.value("failedFiles").toStringList().size(), fbxFiles.size());
    QVERIFY2(fbxInfo.value("applied").toInt() > 8, qPrintable(fbxInfo.value("notice").toString()));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelPskExternalAnimationDrive() {
    try {
    const QFileInfo target(requireFixture("FORMAVIEW_PSK_TARGET"));
    const QFileInfo psa(requireFixture("FORMAVIEW_PSK_PSA"));
    const QFileInfo psa2(requireFixture("FORMAVIEW_PSK_PSA2"));
    const QFileInfo incompatible(requireFixture("FORMAVIEW_PSK_INCOMPATIBLE"));
    if (!target.exists() || !psa.exists() || !psa2.exists() || !incompatible.exists())
      QSKIP("Set FORMAVIEW_PSK_TARGET/PSA/PSA2/INCOMPATIBLE to real ActorX inputs");
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(target.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable(), 30000);
    QVERIFY(session->canAttachExternalAnimation());
    QCOMPARE(session->externalInfo().value("format").toString(), QString("psa"));
    QTRY_VERIFY(item("animExternalAttach") && item("animExternalAttach")->isVisible() &&
                item("animExternalAttach")->property("hint").toString().contains("PSA"));
    auto *dialog = window_->findChild<QObject *>("externalAnimationDialog");
    QVERIFY(dialog);
    QVERIFY(dialog->property("nameFilters").toStringList().join(' ').contains("*.psa"));
    const auto original = session->frame();
    const auto hash = session->info().value("sha256");
    const auto bones = session->bones();
    const auto bindings = session->bindings();
    session->attachExternalAnimation(incompatible.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->externalBusy(), 30000);
    QVERIFY(!session->animated());
    QCOMPARE(session->externalInfo().value("status").toString(), QString("refused"));
    // item() intentionally returns only visible items. Bindings can settle
    // after the async completion signal, and an invisible remove is null.
    QTRY_VERIFY(item("animExternalStatus"));
    QVERIFY(!item("animExternalRemove"));
    QCOMPARE(session->frame()->vertices.size(), original->vertices.size());
    // One dialog can queue multiple sources, each with its own config and
    // animation order. The target remains the selected PSK throughout.
    session->attachExternalAnimation(psa.absoluteFilePath());
    session->attachExternalAnimation(psa2.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->externalBusy(), 30000);
    QVERIFY2(session->animated(), qPrintable(session->externalInfo().value("notice").toString()));
    session->setRootLock(false);
    QCOMPARE(session->externalInfo().value("status").toString(), QString("verified"));
    const int count = session->clips().size();
    QVERIFY(count >= 2);
    QTRY_VERIFY(item("animClip"));
    QTRY_COMPARE(item("animClip")->property("currentIndex").toInt(), session->clipIndex());
    auto *animationTab = item("modelSection_animation");
    QVERIFY(animationTab);
    QTest::mouseClick(window_, Qt::LeftButton, {}, animationTab->mapToScene(animationTab->boundingRect().center()).toPoint());
    QTRY_VERIFY(item("motionClipSource"));
    const auto verifySource = [&](int index, const QFileInfo &source) {
      session->setClipIndex(index);
      QTRY_COMPARE(item("animClip")->property("currentIndex").toInt(), index);
      QCOMPARE(session->clips()[index].toMap().value("sourcePath").toString(), source.absoluteFilePath());
      QTRY_COMPARE(item("motionClipSource")->property("value").toString(), source.absoluteFilePath());
      QTRY_VERIFY(item("animClip")->property("displayText").toString().endsWith(source.fileName()));
      QCOMPARE(item("animClip")->property("currentText").toString(), session->clipInfo().value("name").toString());
    };
    const auto originalIndex = session->clipIndex();
    verifySource(0, psa);
    verifySource(count - 1, psa2);
    session->setClipIndex(originalIndex);
    QCOMPARE(session->info().value("sha256"), hash);
    QCOMPARE(session->bones(), bones);
    QCOMPARE(session->bindings(), bindings);
    QTRY_VERIFY(item("animExternalAttach")->isEnabled());
    session->setLoop(true);
    session->setSpeed(1.0);
    const auto playRevision = session->frame()->revision;
    session->togglePlay();
    QVERIFY(session->playing());
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > playRevision && session->time() > 0.01, 10000);
    session->togglePlay();
    QVERIFY(!session->playing());
    // Compare against the established PSA-first paired path, preserving the
    // PSK model's normalization, at a nonzero time for BOTH sources.
    const auto targetDoc = readModelDocument(target.absoluteFilePath(), {});
    for (const auto &file : {psa, psa2}) {
      const auto config = file.dir().filePath(file.completeBaseName() + ".config");
      QVERIFY(QFileInfo::exists(config));
      const auto paired = readModelDocument(file.absoluteFilePath(), {},
                                            target.absoluteFilePath(), config);
      QVERIFY(!paired->referenceRejected && paired->pairSource);
      QVERIFY(!paired->companionPath.isEmpty());
      int index = -1;
      for (int i = 0; i < count; ++i)
        if (session->clips()[i].toMap().value("name") == paired->clips[0].toMap().value("name"))
          index = i;
      QVERIFY(index >= 0);
      session->setClipIndex(index);
      const double seconds = paired->animationClips[0].start +
          (paired->animationClips[0].end - paired->animationClips[0].start) * 0.43;
      const auto revision = session->frame()->revision;
      session->seek(seconds);
      QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revision, 30000);
      paired->center = targetDoc->center;
      paired->radius = targetDoc->radius;
      const auto expected = buildAnimationFrame(*paired, 0, seconds, 1, true);
      const auto actual = session->frame();
      QCOMPARE(actual->vertices.size(), expected->vertices.size());
      double error = 0, moved = 0;
      for (std::size_t i = 0; i < actual->vertices.size(); ++i) {
        const auto &a = actual->vertices[i];
        const auto &b = expected->vertices[i];
        error = std::max(error, static_cast<double>(QVector3D(a.x-b.x,a.y-b.y,a.z-b.z).length()));
        if (i < original->vertices.size()) {
          const auto &o = original->vertices[i];
          moved = std::max(moved, static_cast<double>(QVector3D(a.x-o.x,a.y-o.y,a.z-o.z).length()));
        }
      }
      qInfo() << "PSK drive" << file.fileName() << "pose max error" << error << "vertex change" << moved;
      QVERIFY(error < 1e-5);
      QVERIFY(moved > 0.01);
      QVERIFY(session->frameError().isEmpty());
      save("psk-drive-" + file.completeBaseName());
    }
    session->attachExternalAnimation(incompatible.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->externalBusy(), 30000);
    QCOMPARE(session->externalInfo().value("status").toString(), QString("refused"));
    QCOMPARE(session->clips().size(), count);
    QVERIFY(session->animated());
    const auto roots = session->rootCandidates();
    QVERIFY(!roots.isEmpty());
    session->setRootIndex(roots.first().toMap().value("index").toInt());
    session->setRootLock(true);
    QVERIFY(session->rootLockInfo().value("rootMapped").toBool());
    QCOMPARE(session->rootLockInfo().value("status").toString(), QString("locked"));
    const auto rootRevision = session->frame()->revision;
    session->setRootBase(1);
    session->seek(session->clipInfo().value("end").toDouble() * 0.5);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > rootRevision, 10000);
    QVERIFY(session->frameError().isEmpty());
    session->setRootLock(false);
    QCOMPARE(session->info().value("sha256"), hash);
    session->detachExternalAnimation();
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable() && !session->animated(), 30000);
    QVERIFY(session->canAttachExternalAnimation());
    QCOMPARE(session->info().value("sha256"), hash);
    QCOMPARE(session->bones(), bones);
    QCOMPARE(session->frame()->vertices.size(), original->vertices.size());
    for (std::size_t i = 0; i < original->vertices.size(); ++i) {
      QCOMPARE(session->frame()->vertices[i].x, original->vertices[i].x);
      QCOMPARE(session->frame()->vertices[i].y, original->vertices[i].y);
      QCOMPARE(session->frame()->vertices[i].z, original->vertices[i].z);
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void animatedInspectionControls_data() {
    QTest::addColumn<bool>("actor");
    QTest::newRow("fbx") << false;
    QTest::newRow("psk") << true;
  }
  void animatedInspectionControls() {
    try {
    QFETCH(bool, actor);
    const QFileInfo target(requireFixture(actor ? "FORMAVIEW_PSK_TARGET" : "FORMAVIEW_ANIMATION_TARGET"));
    const QFileInfo animation(requireFixture(actor ? "FORMAVIEW_PSK_PSA" : "FORMAVIEW_ANIMATION_EXTERNAL"));
    if (!target.exists() || !animation.exists()) QSKIP("Set real PSK/PSA and FBX animation inputs");
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    window_->showNormal();
    window_->resize(1600,900);
    desktop_->openPath(target.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable(),30000);
    const auto originalClips = session->clips();
    const bool originalAnimated = session->animated();
    session->attachExternalAnimation(animation.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->externalBusy() && session->animated(),30000);
    QVERIFY(session->externalInfo().value("driven").toBool());
    session->setMode(0);
    session->setRootLock(false);
    session->setSpeed(1);
    session->setLoop(true);
    if (!session->playing()) session->togglePlay();
    QTRY_VERIFY(item("animOptions"));
    if (!item("animSpeed")) {
      auto *options = item("animOptions");
      options->forceActiveFocus(Qt::TabFocusReason);
      QTest::keyClick(window_, Qt::Key_Space);
    }
    QTRY_VERIFY(item("animSpeed"));
    auto *speed = item("animSpeed");
    speed->forceActiveFocus();
    QTest::keyClick(window_,Qt::Key_A,Qt::ControlModifier);
    QTest::keyClick(window_,Qt::Key_0);
    QTest::keyClick(window_,Qt::Key_Period);
    QTest::qWait(200); // Many animation notifications while the value is partial.
    QCOMPARE(speed->property("text").toString(),QString("0."));
    QTest::keyClick(window_,Qt::Key_5);
    QTest::keyClick(window_,Qt::Key_0);
    QTest::qWait(150);
    QCOMPARE(speed->property("text").toString(),QString("0.50"));
    QTest::keyClick(window_,Qt::Key_Return);
    QTRY_COMPARE(session->speed(),0.5);
    QVERIFY(session->playing());
    const auto started = session->time();
    QTRY_VERIFY(session->time() != started);
    for (const auto &text : {QString("0.1"), QString("8"), QString("0.0001"), QString("1e2")}) {
      speed->forceActiveFocus();
      QTest::keyClick(window_,Qt::Key_A,Qt::ControlModifier);
      QInputMethodEvent input;
      input.setCommitString(text);
      QCoreApplication::sendEvent(speed,&input);
      QCOMPARE(speed->property("text").toString(),text);
      QTest::keyClick(window_,Qt::Key_Return);
      QCOMPARE(session->speed(),text.toDouble());
      QVERIFY(session->playing());
    }
    speed->setFocus(false);
    QTRY_COMPARE(speed->property("text").toString(),QString("100.00"));
    session->setSpeed(0.0001);
    QTRY_COMPARE(speed->property("text").toString(),QString("0.0001"));
    for (double invalid : {0.0, -1.0, std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::quiet_NaN()}) {
      session->setSpeed(invalid);
      QCOMPARE(session->speed(),0.0001);
    }
    session->setSpeed(std::numeric_limits<double>::max());
    QTest::qSleep(1100); // Delayed tick: finite speed must not produce an infinite clock.
    QCoreApplication::processEvents();
    QVERIFY(std::isfinite(session->time()));
    QVERIFY(session->time()>=session->clipInfo().value("start").toDouble());
    QVERIFY(session->time()<=session->clipInfo().value("end").toDouble());
    QVERIFY(session->playing());
    session->setSpeed(0.5);
    session->togglePlay();
    const double seconds = session->clipInfo().value("start").toDouble() +
        (session->clipInfo().value("end").toDouble()-session->clipInfo().value("start").toDouble())*.43;
    auto revision = session->frame()->revision;
    session->seek(seconds);
    QTRY_VERIFY_WITH_TIMEOUT(session->frame()->revision > revision,10000);
    const auto pose = session->frameFor(false);
    const auto source = readModelDocument(target.absoluteFilePath(),{});
    const auto meshIndex = static_cast<std::size_t>(session->meshIndex());
    const auto &mesh = source->meshes.at(meshIndex);
    std::size_t offset = 0;
    for (std::size_t i=0;i<meshIndex;++i) offset += source->meshes[i].triangles.size();
    const auto clickControl = [&](const char *name) {
      auto *control = item(name);
      QVERIFY(control);
      QTest::mouseClick(window_,Qt::LeftButton,Qt::NoModifier,
          control->mapToScene(QPointF(control->width()/2,control->height()/2)).toPoint());
    };
    clickControl("modelModeTab1");
    QTRY_VERIFY_WITH_TIMEOUT(session->frameFor(true) && session->frameFor(true)->uv && session->mode()==1,10000);
    QVERIFY(session->frameFor(true)->lines);
    QVERIFY(!session->frameFor(true)->vertices.empty());
    QCOMPARE(session->frameFor(false)->vertices.size(),mesh.triangles.size());
    for (std::size_t i=0;i<mesh.triangles.size();i+=97) {
      const auto &a=session->frameFor(false)->vertices[i];
      const auto &b=pose->vertices.at(offset+i);
      QCOMPARE(a.x,b.x); QCOMPARE(a.y,b.y); QCOMPARE(a.z,b.z);
    }
    const auto uv = session->frameFor(true);
    revision = uv->revision;
    session->seek(session->clipInfo().value("end").toDouble()*.71);
    QTRY_VERIFY_WITH_TIMEOUT(session->frameFor(true)->revision > revision,10000);
    QCOMPARE(session->frameFor(true)->vertices.size(),uv->vertices.size());
    for (std::size_t i=0;i<uv->vertices.size();i+=73) {
      const auto &a=session->frameFor(true)->vertices[i], &b=uv->vertices[i];
      QCOMPARE(a.x,b.x); QCOMPARE(a.y,b.y); QCOMPARE(a.u,b.u); QCOMPARE(a.v,b.v);
    }
    save(actor ? "psk-animation-uv" : "fbx-animation-uv");
    session->selectBinding(0);
    std::vector<int> counts(mesh.skins.at(0).bones.size());
    for (const auto &weights : mesh.skins.at(0).weights)
      for (const auto &w : weights) if (w.value>0) ++counts.at(w.bone);
    const int bone = static_cast<int>(std::max_element(counts.begin(),counts.end())-counts.begin());
    session->selectBone(bone);
    clickControl("modelModeTab2");
    session->seek(seconds);
    QTRY_VERIFY_WITH_TIMEOUT(session->frameFor(false)->heat && session->mode()==2,10000);
    QTest::qWait(100);
    const auto heat=session->frameFor(false);
    QCOMPARE(heat->vertices.size(),mesh.triangles.size());
    bool positive = false;
    for (std::size_t i=0;i<mesh.triangles.size();++i) {
      double weight=0;
      const auto &sourceWeights = mesh.skins.at(0).weights.at(mesh.corners.at(mesh.triangles[i]));
      for (const auto &w : sourceWeights)
        if (w.bone==bone) weight+=w.value;
      const auto &a=heat->vertices[i], &b=pose->vertices.at(offset+i);
      if (sourceWeights.empty()) QVERIFY(std::isnan(a.weight));
      else QVERIFY(std::abs(a.weight-weight)<1e-6);
      positive |= weight>0;
      QCOMPARE(a.x,b.x); QCOMPARE(a.y,b.y); QCOMPARE(a.z,b.z);
    }
    QVERIFY(positive);
    save(actor ? "psk-animation-weights" : "fbx-animation-weights");
    clickControl("modelModeTab0");
    QTRY_VERIFY_WITH_TIMEOUT(!session->frameFor(false)->heat,10000);
    auto *view = qobject_cast<ModelView *>(item("modelViewport"));
    QVERIFY(view);
    view->orbit(0,0); // Fix the camera for the renderer comparison.
    view->setGridVisible(false); view->setAxesVisible(false);
    const auto pixels = [&]() {
      QTest::qWait(100);
      const auto image=captureWindow(window_);
      const auto pos=view->mapToScene(QPointF());
      const double scale=static_cast<double>(image.width())/window_->width();
      return image.copy(qRound(pos.x()*scale),qRound(pos.y()*scale),
                        qRound(view->width()*scale),qRound(view->height()*scale));
    };
    const auto solid=pixels();
    item("modelPane")->setProperty("previewMode", 3);
    QTRY_VERIFY(view->wireframeVisible());
    const auto wire=pixels();
    QVERIFY(!wire.isNull() && wire!=solid);
    save(actor ? "psk-animation-wireframe" : "fbx-animation-wireframe");
    item("modelPane")->setProperty("previewMode", 0);
    QTRY_VERIFY(!view->wireframeVisible());
    QCOMPARE(pixels(),solid);
    // A burst of view/pose changes while a worker is active lands on the
    // latest requested view, even paused.
    session->setMode(1); session->setMode(2); session->setMode(0);
    session->seek(seconds);
    QTRY_VERIFY_WITH_TIMEOUT(session->frameFor(false) && !session->frameFor(false)->heat && !session->frameFor(true),10000);
    QVERIFY(session->frameError().isEmpty());
    session->detachExternalAnimation();
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->inspectable() && session->animated()==originalAnimated,30000);
    QCOMPARE(session->clips(), originalClips);
    // The same wireframe switch also works on the restored static model.
    view = qobject_cast<ModelView *>(item("modelViewport"));
    QVERIFY(view);
    const auto staticSolid=pixels();
    item("modelPane")->setProperty("previewMode", 3);
    QTRY_VERIFY(view->wireframeVisible());
    QVERIFY(pixels()!=staticSolid);
    item("modelPane")->setProperty("previewMode", 0);
    QTRY_VERIFY(!view->wireframeVisible());
    QCOMPARE(pixels(),staticSolid);
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void renderAnimatedTextureResidency() {
    struct Metrics { std::atomic<std::uint64_t> uploaded[6]{}; std::atomic<bool> restored{}; std::atomic<std::uint64_t> restoredUpload{}; };
    const auto metrics = std::make_shared<Metrics>();
    QQuickWindow window;
    window.resize(320,240);
    auto renderer = std::make_unique<formaview::render::Item>(window.contentItem());
    renderer->setSize(QSizeF(320,240));
    renderer->observe = [metrics](formaview::render::Observation o) {
      if (!o.released && o.frame_revision >= 100001 && o.frame_revision <= 100006 && o.uploaded_bytes)
        metrics->uploaded[o.frame_revision-100001].store(o.uploaded_bytes);
      if (o.resident_hit && o.frame_revision==100005) {
        metrics->restoredUpload.store(o.uploaded_bytes); metrics->restored.store(true);
      }
    };
    auto pixels=std::make_shared<formaview::render::Texture>();
    pixels->width=pixels->height=4; pixels->rgba.assign(4*4*4,1.F);
    auto frame=std::make_shared<formaview::render::Frame>();
    frame->vertices={{-.5F,-.5F,0},{.5F,-.5F,0},{0,.5F,0}};
    frame->rgba={1,1,1,1}; frame->textures={pixels}; frame->revision=100001;
    frame->draws={{0,3,0,false,{}}};
    renderer->setFrame(frame); window.show();
    QTRY_VERIFY_WITH_TIMEOUT(metrics->uploaded[0].load()>0,10000);
    const auto image=captureWindow(&window); QVERIFY(!image.isNull());
    auto next=std::make_shared<formaview::render::Frame>(*frame); next->revision=100002;
    renderer->setFrame(next);
    QTRY_VERIFY_WITH_TIMEOUT(metrics->uploaded[1].load()>0,10000);
    QCOMPARE(captureWindow(&window),image);
    const auto textureBytes=pixels->rgba.size()*sizeof(float);
    QCOMPARE(metrics->uploaded[0].load()-metrics->uploaded[1].load(),textureBytes);
    next=std::make_shared<formaview::render::Frame>(*next); next->revision=100003;
    next->textures={std::make_shared<formaview::render::Texture>(*pixels)};
    renderer->setFrame(next);
    QTRY_VERIFY_WITH_TIMEOUT(metrics->uploaded[2].load()>0,10000);
    QCOMPARE(metrics->uploaded[2].load(),metrics->uploaded[0].load());
    next=std::make_shared<formaview::render::Frame>(*next); next->revision=100004;
    next->textures.clear(); next->draws[0].texture=-1;
    renderer->setFrame(next);
    QTRY_VERIFY_WITH_TIMEOUT(metrics->uploaded[3].load()>0,10000);
    QCOMPARE(metrics->uploaded[3].load(),metrics->uploaded[1].load());
    auto cached=std::make_shared<formaview::render::Frame>(*frame);
    cached->revision=100005; cached->cacheable=true;
    renderer->setFrame(cached);
    QTRY_VERIFY_WITH_TIMEOUT(metrics->uploaded[4].load()>0,10000);
    next=std::make_shared<formaview::render::Frame>(*cached);
    next->revision=100006; next->cacheable=false;
    renderer->setFrame(next);
    QTRY_VERIFY_WITH_TIMEOUT(metrics->uploaded[5].load()>0,10000);
    renderer->setFrame(cached);
    QTRY_VERIFY_WITH_TIMEOUT(metrics->restored.load(),10000);
    QCOMPARE(metrics->restoredUpload.load(),std::uint64_t{0});
    renderer.reset(); window.hide(); window.releaseResources();
  }
  void modelReviewContracts() {
    try {
    const QDir samples(requireFixture("FORMAVIEW_REVIEW_SAMPLES"));
    QVERIFY2(!requireFixture("FORMAVIEW_REVIEW_SAMPLES").isEmpty(), "Set FORMAVIEW_REVIEW_SAMPLES");
    for (const auto &name : {QString("negative-scale.gltf"), QString("zero-scale.gltf")}) {
      const auto document = readModelDocument(samples.filePath(name), {});
      QVERIFY(document->animated());
      const auto local = document->localAt(0, .5).at(0);
      QCOMPARE(local[0], name.startsWith("negative") ? -2.0 : 0.0);
      QCOMPARE(local[5], 3.0);
      QCOMPARE(local[10], 4.0);
      QCOMPARE(local[3], .5);
    }
    {
      const auto document = readModelDocument(samples.filePath("multi-morph.gltf"), {});
      QVERIFY(document->animated());
      // Weights channel supported since 2026-10-23: it starts at the static
      // defaults (0.25,0.5) and animates to zero, so at t=0.5 the weights are
      // (0.125,0.25) and the expected point is half the old static default.
      QVERIFY2(!document->warnings.join(';').contains("Unsupported animation path"),
               qPrintable(document->warnings.join(';')));
      const auto frame = buildAnimationFrame(*document, 0, .5, 1);
      const auto point = QVector3D(frame->vertices[0].x,frame->vertices[0].y,frame->vertices[0].z) * document->radius + document->center;
      QVERIFY((point - QVector3D(.5,0,.375)).length() < 1e-5);
    }
    {
      // A nonidentity display basis must be applied exactly once, even when
      // the mesh has no skin weights. The expected source position is known.
      auto document = readModelDocument(samples.filePath("negative-scale.gltf"), {});
      document->displayBasis.rotate(-90,1,0,0);
      for (auto &mesh : document->meshes)
        for (auto &point : mesh.points) point = document->displayBasis.map(point);
      document->center = {}; document->radius = 1;
      const auto frame = buildAnimationFrame(*document, 0, .5, 1);
      const auto &v = frame->vertices[1];
      QVERIFY((QVector3D(v.x,v.y,v.z) - QVector3D(-1.5,0,0)).length() < 1e-5);
      const auto &top = frame->vertices[2];
      QVERIFY((QVector3D(top.x,top.y,top.z) - QVector3D(.5,0,-3)).length() < 1e-5);
    }
    {
      formaview::Matrix4 identity{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
      std::vector<formaview::Matrix4> locals(20000, identity);
      std::vector<std::int32_t> parents(20000);
      for (int i=0;i<19999;++i) parents[i]=i+1;
      parents.back()=-1;
      QCOMPARE(chainWorlds(locals,parents).front(),identity);
      parents.back()=0;
      QVERIFY_THROWS_EXCEPTION(formaview::skeletal::Failure, (void)chainWorlds(locals,parents));
    }
    {
      const auto path=samples.filePath("invalid-weights.gltf");
      const auto document=readModelDocument(path,{});
      QVERIFY(document->animated());
      QVERIFY(document->warnings.join(';').contains("invalid source skin weights"));
      QVERIFY(!document->meshes.front().skinDeformationValid);
      QVERIFY(document->meshes.front().skins.front().weights[0][0].value<0);
      QVERIFY_THROWS_EXCEPTION(formaview::skeletal::Failure, (void)buildAnimationFrame(*document,0,.5,1));
      ModelSession invalid;
      invalid.open(path);
      QTRY_VERIFY_WITH_TIMEOUT(!invalid.busy() && invalid.animated(),10000);
      invalid.togglePlay();
      QTRY_VERIFY_WITH_TIMEOUT(!invalid.playing() && invalid.frameError().contains("Invalid source skin weights"),10000);
      const auto error=invalid.frameError();
      QTest::qWait(100); QCOMPARE(invalid.frameError(),error);
    }
    ModelSession session;
    {
      ModelDocument data;
      data.meshes.resize(1);
      data.meshes[0].skins.resize(1);
      auto &skin = data.meshes[0].skins[0];
      skin.weights = {{{0, 1.0}}};
      skin.palette = {QVariantMap{{"bind", 1.0}}};
      const auto original = modelSourceDigest(data);
      skin.weights[0][0].value = .75;
      QVERIFY(modelSourceDigest(data) != original);
      skin.weights[0][0].value = 1.0;
      QCOMPARE(modelSourceDigest(data), original);
      skin.palette = {QVariantMap{{"bind", 2.0}}};
      QVERIFY(modelSourceDigest(data) != original);
    }
    for (const auto &source : {requireFixture("FORMAVIEW_ANIMATION_TARGET"),
                               requireFixture("FORMAVIEW_ANIMATION_EXTERNAL")}) {
      QVERIFY(QFileInfo::exists(source));
      session.open(source);
      QTRY_VERIFY_WITH_TIMEOUT(!session.busy() && session.inspectable(), 30000);
      const auto notifiedIdle=std::make_shared<bool>(false);
      const auto comparisonSignal=QObject::connect(&session,&ModelSession::changed,&session,[&session,notifiedIdle] {
        if (!session.compareBusy() && !session.compareResult().isEmpty()) *notifiedIdle=true;
      });
      session.compareSkeletonWith(source);
      QTRY_VERIFY_WITH_TIMEOUT(!session.compareBusy(), 30000);
      QVERIFY2(session.compareError().isEmpty(), qPrintable(session.compareError()));
      QVERIFY(*notifiedIdle);
      QObject::disconnect(comparisonSignal);
      const auto result = session.compareResult();
      QCOMPARE(result.value("structureVerdict").toString(), QString("structuralDirect"));
      QCOMPARE(result.value("applicabilityVerdict").toString(), QString("directApplicable"));
      QCOMPARE(result.value("missingInExternal").toInt(), 0);
      QCOMPARE(result.value("externalOnly").toInt(), 0);
      for (const auto &row : result.value("rows").toList())
        QCOMPARE(row.toMap().value("status").toString(), QString("matched"));
      session.clear();
      QVERIFY(session.compareResult().isEmpty() && session.compareError().isEmpty());
    }
    const QDir edge(requireFixture("FORMAVIEW_EDGE_SAMPLES_DIR"));
    session.open(edge.filePath("multi-skin.gltf"));
    QTRY_VERIFY_WITH_TIMEOUT(!session.busy() && session.frame(), 30000);
    session.selectMesh(0); session.classifyMesh("review", 0, false);
    session.selectMesh(1); session.classifyMesh("review", 1, false);
    session.setMode(0); session.requestLod(0);
    const auto source = readModelDocument(edge.filePath("multi-skin.gltf"),{});
    QTRY_COMPARE_WITH_TIMEOUT(session.frame()->vertices.size(), source->meshes[0].triangles.size(), 10000);
    // Clear with a pose job in flight. No synchronous future wait and no
    // obsolete frame/result may land into the next file.
    session.seek(.8);
    QElapsedTimer clearClock; clearClock.start(); session.clear();
    qInfo() << "review clear ms" << clearClock.nsecsElapsed()/1e6;
    session.open(samples.filePath("negative-scale.gltf"));
    QTRY_VERIFY_WITH_TIMEOUT(!session.busy() && session.frame(), 10000);
    QCOMPARE(session.path(), samples.filePath("negative-scale.gltf"));
    QTest::qWait(150);
    QVERIFY(session.frameError().isEmpty());
    QCOMPARE(session.frame()->vertices.size(), std::size_t(3));
    const auto revision=session.frame()->revision;
    session.seek(.7); session.setMaterialOnly(true);
    QTRY_VERIFY_WITH_TIMEOUT(session.frame()->revision!=revision,10000);
    const auto frame=session.frame();
    QVector3D centroid;
    for (const auto &vertex : frame->vertices) centroid+=QVector3D(vertex.x,vertex.y,vertex.z)/3;
    session.pick(QMatrix4x4{},QPointF(centroid.x(),centroid.y()));
    QVERIFY2(!session.picked().isEmpty(),"Non-UV material edit must not leave the presented-state guard stale");
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelSkeletonCompareFlow() {
    try {
    // M07 skeleton comparison product flow: background compare of the
    // current document against a chosen FBX with separate structure
    // verdict, merged difference rows and a differences-only filter.
    const auto current =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_TARGET"));
    const auto other =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_EXTERNAL"));
    if (!current.exists() || !other.exists()) {
      QSKIP("Set FORMAVIEW_ANIMATION_TARGET and FORMAVIEW_ANIMATION_EXTERNAL");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(current.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() ||
                                 !session->error().isEmpty(),
                             30000);
    QVERIFY2(session->inspectable(), qPrintable(session->error()));
    QVERIFY(session->hasComparableSkeleton());
    session->compareSkeletonWith(other.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy() &&
                                 (session->compareResult().size() > 1 ||
                                  !session->compareError().isEmpty()),
                             30000);
    QVERIFY2(session->compareError().isEmpty(),
             qPrintable(session->compareError()));
    const auto result = session->compareResult();
    QVERIFY(result.contains("structureVerdict"));
    QVERIFY(result.contains("applicabilityVerdict"));
    QVERIFY(result.contains("matched"));
    QVERIFY(result.value("bonesA").toInt() > 0);
    QVERIFY(result.value("bonesB").toInt() > 0);
    // Structure and applicability are separate verdicts: the applicability
    // label must follow the structure outcome plus reference sufficiency.
    const auto structure = result.value("structureVerdict").toString();
    const auto applicability =
        result.value("applicabilityVerdict").toString();
    if (structure == "structuralDirect")
      QVERIFY(applicability == "directApplicable" ||
              applicability == "structureOnly");
    else if (structure == "partial")
      QCOMPARE(applicability, QStringLiteral("trialOnly"));
    else if (structure == "ambiguous")
      QCOMPARE(applicability, QStringLiteral("ambiguousMapping"));
    else
      QCOMPARE(applicability, QStringLiteral("notApplicable"));
    const auto rows = result.value("rows").toList();
    QVERIFY(rows.size() > 0);
    QVERIFY(std::any_of(rows.cbegin(), rows.cend(), [](const QVariant &row) {
      return row.toMap().value("status").toString() == "matched";
    }));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13RealGltfEvidence() {
    try {
    namespace tv=formaview::skeletal::transform;
    const auto path=requireFixture("FORMAVIEW_GLTF_ANIMATION_SAMPLE");QVERIFY(QFileInfo::exists(path));
    const auto document=readModelDocument(path,{});QVERIFY(document->transformEvidence);
    const auto e=document->transformEvidence({});
    QVERIFY(e.fullNodeDomain);QVERIFY(e.nativeSkinBindings.has_value());QVERIFY(!e.nativeSkinBindings->empty());
    std::vector<tv::Pair> pairs;for(std::size_t i=0;i<e.nodes.size();++i)pairs.push_back({i,i});
    const auto report=tv::validate(e,e,pairs);
    QFile proof(root_+"/r13-real-gltf.json");QVERIFY(proof.open(QIODevice::WriteOnly));
    proof.write(QJsonDocument(QJsonObject{{"path",path},{"sha256",QString::fromStdString(e.sha256)},
      {"nodes",static_cast<int>(e.nodes.size())},{"bindings",static_cast<int>(e.nativeSkinBindings->size())},
      {"verdict",static_cast<int>(report.verdict)},{"reason",static_cast<int>(report.reason)}}).toJson());proof.close();
    // Independent source JSON audit (p27-quaternion-audit.json) found 226
    // rotations outside the exact float rounding cell. Preserve rejection;
    // do not expand the unit-quaternion budget to make a real asset pass.
    int outside=0;double worstNorm=0;
    for(const auto &node:e.nodes)if(node.restLocal) {
      double norm=0;for(double q:node.restLocal->rotation)norm+=q*q;
      worstNorm=std::max(worstNorm,std::abs(norm-1));if(std::abs(norm-1)>1e-10)++outside;
    }
    QCOMPARE(outside,226);QVERIFY(worstNorm>1e-6&&worstNorm<1.3e-6);
    QCOMPARE(report.verdict,tv::Verdict::Insufficient);QCOMPARE(report.reason,tv::Reason::InvalidInput);
    QCOMPARE(report.sourceNode,std::optional<std::size_t>{4});
    QVERIFY(!report.targetNode.has_value());
    qInfo()<<"R13 real glTF conservative rejection"<<outside<<"rotations; worst norm squared error"<<worstNorm;
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13MalformedDecoderEvidence() {
    try {
    auto source=readModelDocument(requireFixture("FORMAVIEW_R13_SAMPLES")+"/reach-a.gltf",{});
    QVERIFY(source->decoderSnapshot);
    for(int fault=0;fault<4;++fault){
      auto bad=std::make_shared<ModelDecoderSnapshot>(*source->decoderSnapshot);
      auto data=std::make_shared<formaview::gltf::GltfAnimationData>(*bad->animations);
      auto &c=data->clips[0].channels[0];QVERIFY(c.times.size()>1);QVERIFY(!c.values.empty());
      if(fault==0)c.times[1]=c.times[0];
      if(fault==1)c.values[0]=std::numeric_limits<double>::quiet_NaN();
      if(fault==2)c.values.pop_back();
      if(fault==3){c.times.clear();c.values.clear();}
      bad->animations=data;
      QCOMPARE(compareFixedDecoder(bad,bad).value("verdict").toString(),QString("insufficient"));
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelGpuTickBacklog() {
    try {
    // The legacy desktop suite deliberately selects CPU for its CPU oracles.
    // Scope this new GPU-specific contract without changing other cases.
    const bool hadSkinning=qEnvironmentVariableIsSet("FORMAVIEW_SKINNING");
    const auto oldSkinning=qgetenv("FORMAVIEW_SKINNING");
    const auto restoreSkinning=qScopeGuard([&]{if(hadSkinning)qputenv("FORMAVIEW_SKINNING",oldSkinning);else qunsetenv("FORMAVIEW_SKINNING");});
    qunsetenv("FORMAVIEW_SKINNING");
    // Real Anke, deterministic delivery boundary: render notifications can
    // accumulate during a native modal resize, without a new model pose.
    const auto target=requireFixture("FORMAVIEW_PSK_TARGET"),animation=requireFixture("FORMAVIEW_PSK_PSA");
    QVERIFY(QFileInfo::exists(target));QVERIFY(QFileInfo::exists(animation));
    ModelSession session;QQuickWindow first,second;
    const auto cleanup=qScopeGuard([&]{session.attachRenderWindow(nullptr);session.clear();first.hide();second.hide();first.releaseResources();second.releaseResources();});
    session.enableGpuSkinning(true);session.open(target);
    QTRY_VERIFY_WITH_TIMEOUT(session.inspectable(),30000);
    session.attachExternalAnimation(animation);
    QTRY_VERIFY_WITH_TIMEOUT(!session.externalBusy()&&session.animated()&&session.frame()&&session.frame()->geometry,30000);
    session.attachRenderWindow(&first);session.setLoop(true);session.togglePlay();QVERIFY(session.playing());
    QSignalSpy changes(&session,&ModelSession::frameChanged);
    const auto burst=[&](QQuickWindow &window,int count){for(int i=0;i<count;++i)QMetaObject::invokeMethod(&window,"frameSwapped",Qt::DirectConnection);};
    burst(first,128);QThread::msleep(20);
    QCoreApplication::sendPostedEvents(&session,QEvent::MetaCall);
    const int burstPoses=changes.count();evidence_["gpuTickBacklogPoses"]=burstPoses;
    QCOMPARE(burstPoses,1); // Previously 128 unpresented pose evaluations.
    changes.clear();burst(first,32);session.attachRenderWindow(&second);
    QCoreApplication::sendPostedEvents(&session,QEvent::MetaCall);
    QCOMPARE(changes.count(),0); // Already queued callbacks from old window expire.
    burst(second,32);QCoreApplication::sendPostedEvents(&session,QEvent::MetaCall);
    QCOMPARE(changes.count(),1);QVERIFY(session.playing());
    session.togglePlay();changes.clear();burst(second,32);QCoreApplication::sendPostedEvents(&session,QEvent::MetaCall);
    QCOMPARE(changes.count(),0); // Paused playback must remain paused.
    session.togglePlay();changes.clear();burst(second,16);QCoreApplication::sendPostedEvents(&session,QEvent::MetaCall);
    QCOMPARE(changes.count(),1);QVERIFY(session.frameError().isEmpty());
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelMorphStepEndpoint() {
    try {
    const auto directory=requireFixture("FORMAVIEW_R13_STEP");QVERIFY(!directory.isEmpty());
    const auto document=readModelDocument(directory+"/step.gltf",{});
    QFile expected(directory+"/expected.json");QVERIFY(expected.open(QIODevice::ReadOnly));
    const auto last=QJsonDocument::fromJson(expected.readAll()).object().value("last").toArray();
    const auto end=document->animationClips.at(0).end;
    for(double t:{end,end+1.0}){
      const auto weights=document->morphWeightsAt(0,t);QCOMPARE(weights.size(),std::size_t(1));QCOMPARE(weights[0].size(),std::size_t(2));
      for(int i=0;i<last.size();++i)QCOMPARE(weights[0][i],last[i].toDouble());
      const auto worlds=document->worldAt(0,end);
      const auto frame=buildAnimationFrame(*document,0,t,100,false,&worlds);
      const auto &mesh=document->meshes[0];
      for(std::size_t corner=0;corner<mesh.triangles.size();++corner){
        const auto point=mesh.corners[mesh.triangles[corner]];const auto &base=mesh.raw[point];QVector3D p(float(base.x),float(base.y),float(base.z));
        for(int k=0;k<last.size();++k){const auto &delta=mesh.morphTargets[k].positionDeltas[point];p+=QVector3D(float(delta.x),float(delta.y),float(delta.z))*float(last[k].toDouble());}
        p=(document->displayBasis.map(p)-document->center)/std::max(document->radius,1e-6f);
        const auto &actual=frame->vertices[corner];QVERIFY((p-QVector3D(actual.x,actual.y,actual.z)).length()<=1e-4f);
      }
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13MorphEvidence() {
    try {
    const auto dir=requireFixture("FORMAVIEW_R13_MORPH");QVERIFY(!dir.isEmpty());
    const auto original=readModelDocument(dir+"/morph-anim.gltf",{});
    QVERIFY(original->decoderSnapshot);
    QCOMPARE(compareFixedDecoder(original->decoderSnapshot,original->decoderSnapshot).value("verdict").toString(),QString("equivalent"));
    QFile input(dir+"/morph-anim.gltf");QVERIFY(input.open(QIODevice::ReadOnly));
    const auto envelope=QJsonDocument::fromJson(input.readAll()).object();
    const auto folder=root_+"/r13-morph";QVERIFY(QDir().mkpath(folder));
    const auto buffers=envelope.value("buffers").toArray();
    for(const auto &b:buffers){const auto uri=b.toObject().value("uri").toString();
      if(!uri.startsWith("data:")){QVERIFY(!uri.contains(".."));QVERIFY(QFile::copy(dir+"/"+uri,folder+"/"+uri));}}
    const auto load=[&](QJsonObject value,const QString &name){
      const auto path=folder+"/"+name+".gltf";QFile file(path);
      if(!file.open(QIODevice::WriteOnly))return std::shared_ptr<ModelDocument>{};
      file.write(QJsonDocument(value).toJson());file.close();return readModelDocument(path,{});
    };
    auto changed=envelope;auto meshes=changed.value("meshes").toArray();auto mesh=meshes[0].toObject();
    mesh.insert("weights",QJsonArray{0.5,0.0});meshes[0]=mesh;changed.insert("meshes",meshes);
    auto defaults=load(changed,"default");QVERIFY(defaults&&defaults->decoderSnapshot);
    QCOMPARE(compareFixedDecoder(original->decoderSnapshot,defaults->decoderSnapshot).value("reason").toString(),QString("mappedMorphConflict"));
    auto shading=envelope;shading.insert("extensionsUsed",QJsonArray{"KHR_materials_unlit"});
    auto allowed=load(shading,"shading");QVERIFY(allowed&&allowed->decoderSnapshot);
    QCOMPARE(compareFixedDecoder(original->decoderSnapshot,allowed->decoderSnapshot).value("verdict").toString(),QString("equivalent"));
    auto unknown=envelope;unknown.insert("extensionsUsed",QJsonArray{"EXT_unknown_animation"});
    auto rejected=load(unknown,"unknown");QVERIFY(rejected);QVERIFY(!rejected->decoderSnapshot);
    std::stop_source cancelled;cancelled.request_stop();
    QCOMPARE(compareFixedDecoder(original->decoderSnapshot,allowed->decoderSnapshot,cancelled.get_token()).value("verdict").toString(),QString("cancelled"));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13ClipCorrespondence() {
    try {
    const auto source=readModelDocument(requireFixture("FORMAVIEW_R13_SAMPLES")+"/reach-a.gltf",{});
    QVERIFY(source->decoderSnapshot);
    auto base=std::make_shared<ModelDecoderSnapshot>(*source->decoderSnapshot);
    auto data=std::make_shared<formaview::gltf::GltfAnimationData>(*base->animations);
    QVERIFY(!data->clips.empty());auto clip=data->clips[0];
    // Exact dyadic times keep this a strict timestamp-translation control.
    for(auto &ch:clip.channels){QVERIFY(ch.times.size()>1);for(std::size_t k=0;k<ch.times.size();++k)ch.times[k]=static_cast<double>(k);}
    clip.start=0;clip.end=static_cast<double>(clip.channels[0].times.size()-1);clip.name="A";
    data->clips={clip,clip};data->clips[1].name="B";base->animations=data;
    auto target=std::make_shared<ModelDecoderSnapshot>(*base);
    auto shifted=std::make_shared<formaview::gltf::GltfAnimationData>(*data);
    std::reverse(shifted->clips.begin(),shifted->clips.end());
    for(auto &c:shifted->clips){c.start+=8;c.end+=8;for(auto &ch:c.channels)for(auto &t:ch.times)t+=8;}
    target->animations=shifted;
    auto proof=compareFixedDecoder(base,target);
    QCOMPARE(proof.value("verdict").toString(),QString("insufficient"));
    QCOMPARE(proof.value("curveCorrespondence").toMap().value("verdict").toString(),QString("exactKeysUnderTimeTranslation"));
    QVERIFY(!proof.value("curveCorrespondence").toMap().value("floatingEvaluationEquivalent").toBool());
    QCOMPARE(proof.value("curveCorrespondence").toMap().value("pairs").toList().size(),qsizetype(2));
    shifted->clips[0].channels[0].values[0]+=.125;
    QCOMPARE(compareFixedDecoder(base,target).value("curveCorrespondence").toMap().value("verdict").toString(),QString("insufficient"));
    shifted->clips[0].channels[0].values[0]-=.125;
    shifted->clips[0].channels[0].times[1]+=.25;
    QCOMPARE(compareFixedDecoder(base,target).value("curveCorrespondence").toMap().value("verdict").toString(),QString("insufficient"));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }

  void modelR13FixedDecoderCongruence() {
    try {
    // A derived metadata-only envelope is a decoder control, not a second
    // independent asset or a format compatibility proof. Preserve the strict
    // rejection checked by modelR13RealGltfEvidence.
    const auto path=requireFixture("FORMAVIEW_GLTF_ANIMATION_SAMPLE");
    QFile input(path);QVERIFY(input.open(QIODevice::ReadOnly));
    auto rawEnvelope=input.readAll();auto envelope=QJsonDocument::fromJson(rawEnvelope).object();input.close();
    const auto originalGenerator=envelope.value("asset").toObject().value("generator").toString().toUtf8();
    QVERIFY(!originalGenerator.isEmpty());QCOMPARE(rawEnvelope.count(originalGenerator),1);
    rawEnvelope.replace(originalGenerator,"p33 exact textual metadata control");
    auto asset=envelope.value("asset").toObject();
    asset.insert("generator","p32 metadata-only congruence control");envelope.insert("asset",asset);
    const auto folder=root_+"/fixed-decoder-control";QVERIFY(QDir().mkpath(folder));
    const auto buffers=envelope.value("buffers").toArray();QCOMPARE(buffers.size(),1);
    const auto uri=buffers[0].toObject().value("uri").toString();
    QVERIFY(!uri.contains("/")&&!uri.contains("\\")&&!uri.contains(":"));
    QVERIFY(QFile::copy(QFileInfo(path).absolutePath()+"/"+uri,folder+"/"+uri));
    const auto variant=folder+"/variant.gltf";QFile control(variant);QVERIFY(control.open(QIODevice::WriteOnly));
    control.write(rawEnvelope);control.close();
    using Worlds=std::vector<formaview::Matrix4>;
    struct Probe{std::size_t clip;double seconds;Worlds world;};std::vector<Probe> probes;
    auto source=readModelDocument(path,{});QCOMPARE(source->animationClips.size(),std::size_t(120));
    const auto originalEvidence=source->transformEvidence({});const auto staticLocals=source->animNodeLocals;
    for(std::size_t i=0;i<source->animationClips.size();++i){const auto &c=source->animationClips[i];
      for(double f:{0.,.371,1.}){const double t=c.start+(c.end-c.start)*f;probes.push_back({i,t,source->worldAt(i,t)});}}
    const auto decoder=source->decoderSnapshot;
    source.reset();auto target=readModelDocument(variant,{});
    QCOMPARE(compareFixedDecoder(decoder,target->decoderSnapshot).value("verdict").toString(),QString("equivalent"));
    std::stop_source cancelled;cancelled.request_stop();
    QCOMPARE(compareFixedDecoder(decoder,target->decoderSnapshot,cancelled.get_token()).value("verdict").toString(),QString("cancelled"));
    auto altered=std::make_shared<ModelDecoderSnapshot>(*target->decoderSnapshot);altered->metadata.append("different");
    QCOMPARE(compareFixedDecoder(decoder,altered).value("verdict").toString(),QString("insufficient"));
    const auto otherEvidence=target->transformEvidence({});QVERIFY(originalEvidence.sha256!=otherEvidence.sha256);
    QVERIFY(staticLocals==target->animNodeLocals);
    std::size_t matrices=0;for(const auto &p:probes){const auto actual=target->worldAt(p.clip,p.seconds);QVERIFY(p.world==actual);matrices+=actual.size();}
    QCOMPARE(probes.size(),std::size_t(360));QCOMPARE(matrices,std::size_t(90000));
    std::vector<formaview::skeletal::transform::Pair> mapping;for(std::size_t i=0;i<otherEvidence.nodes.size();++i)mapping.push_back({i,i});
    const auto strict=formaview::skeletal::transform::validate(originalEvidence,otherEvidence,mapping);
    QCOMPARE(strict.verdict,formaview::skeletal::transform::Verdict::Insufficient);
    QCOMPARE(strict.reason,formaview::skeletal::transform::Reason::InvalidInput);
    qInfo()<<"P32 fixed decoder 120 clips / 360 poses /"<<matrices<<"exact matrices; format rejection unchanged";
    target.reset();
    const auto reordered=readModelDocument(requireFixture("FORMAVIEW_R13_REAL_REORDER"),{});
    const auto reorderedProof=compareFixedDecoder(decoder,reordered->decoderSnapshot);
    QCOMPARE(reorderedProof.value("verdict").toString(),QString("equivalent"));
    QCOMPARE(reorderedProof.value("mapping").toString(),QString("fullNameBijection"));
    QCOMPARE(reorderedProof.value("mappedPairs").toList().size(),qsizetype(250));
    for(const auto &probe:probes){const auto actual=reordered->worldAt(probe.clip,probe.seconds);
      QCOMPARE(actual.size(),probe.world.size());
      for(std::size_t i=0;i<actual.size();++i)QVERIFY(actual[actual.size()-1-i]==probe.world[i]);}
    qInfo()<<"P34 real reordered 120 clips / 360 poses / 90000 exact mapped matrices";

    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13FbxBindingEvidence() {
    try {
    namespace tv=formaview::skeletal::transform;
    const auto folder=requireFixture("FORMAVIEW_R13_FBX");QVERIFY(!folder.isEmpty());
    for(int mode=0;mode<4;++mode) {
      const auto base=folder+"/inherit-"+QString::number(mode);
      const auto a=formaview::skeletal::FbxDocument::read(std::filesystem::path((base+"-a.fbx").toStdWString()));
      const auto b=formaview::skeletal::FbxDocument::read(std::filesystem::path((base+"-b.fbx").toStdWString()));
      const auto ea=a.transform_evidence(),eb=b.transform_evidence();
      QVERIFY(ea.sha256!=eb.sha256);QVERIFY(ea.bindings.has_value());QCOMPARE(ea.bindings->size(),std::size_t(4));
      std::vector<tv::Pair> pairs;for(std::size_t i=0;i<ea.nodes.size();++i)pairs.push_back({i,i});
      const auto r=tv::validate(ea,eb,pairs);
      if(mode==1) {QCOMPARE(r.verdict,tv::Verdict::Incompatible);QCOMPARE(r.reason,tv::Reason::BindingConflict);}
      else {QCOMPARE(r.verdict,tv::Verdict::Compatible);QCOMPARE(r.reason,tv::Reason::None);}
    }
    auto *session=qobject_cast<ModelSession*>(desktop_->model());QVERIFY(session);
    const auto cleanup=qScopeGuard([&]{desktop_->clearAsset();});
    desktop_->openPath(folder+"/inherit-0-a.fbx");
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable()||!session->error().isEmpty(),30000);
    QVERIFY2(session->inspectable(),qPrintable(session->error()));
    session->compareSkeletonWith(folder+"/inherit-0-b.fbx");
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy()&&(!session->compareResult().isEmpty()||!session->compareError().isEmpty()),30000);
    QVERIFY2(session->compareError().isEmpty(),qPrintable(session->compareError()));
    const auto report=session->compareResult();
    QCOMPARE(report.value("applicabilityVerdict").toString(),QString("compatibleNotDrivable"));
    QCOMPARE(report.value("transformValidation").toMap().value("verdict").toString(),QString("compatible"));
    QCOMPARE(report.value("transformValidation").toMap().value("mapped").toInt(),4);
    QFile proof(root_+"/r13-fbx-proof.json");QVERIFY(proof.open(QIODevice::WriteOnly));proof.write(QJsonDocument::fromVariant(report).toJson());
    desktop_->clearAsset();
    desktop_->openPath(folder+"/inherit-3-a.fbx");
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->path()==folder+"/inherit-3-a.fbx" &&
      (session->inspectable()||!session->error().isEmpty()),30000);
    QVERIFY2(session->inspectable(),qPrintable(session->error()));
    session->compareSkeletonWith(folder+"/inherit-3-b.fbx");
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy()&&(!session->compareResult().isEmpty()||!session->compareError().isEmpty()),30000);
    QVERIFY2(session->compareError().isEmpty(),qPrintable(session->compareError()));
    QCOMPARE(session->compareResult().value("applicabilityVerdict").toString(),QString("directApplicable"));
    QVERIFY(session->compareResult().value("transformValidation").toMap().value("promotionEnabled").toBool());
    QFile normal(root_+"/r13-fbx-normal-proof.json");QVERIFY(normal.open(QIODevice::WriteOnly));normal.write(QJsonDocument::fromVariant(session->compareResult()).toJson());
    QTRY_VERIFY(item("modelPane"));
    auto *pane=item("modelPane");pane->setProperty("showCompare",true);
    QTest::qWait(100);QVERIFY(captureWindow(window_).save(root_+"/r13-fbx-normal.png"));
    pane->setProperty("showCompare",false);
    // p35: the conflicting pair publishes a located binding fault; verdict/reason stay as before.
    desktop_->clearAsset();
    desktop_->openPath(folder+"/inherit-1-a.fbx");
    QTRY_VERIFY_WITH_TIMEOUT(!session->busy() && session->path()==folder+"/inherit-1-a.fbx" &&
      (session->inspectable()||!session->error().isEmpty()),30000);
    QVERIFY2(session->inspectable(),qPrintable(session->error()));
    session->compareSkeletonWith(folder+"/inherit-1-b.fbx");
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy()&&(!session->compareResult().isEmpty()||!session->compareError().isEmpty()),30000);
    QVERIFY2(session->compareError().isEmpty(),qPrintable(session->compareError()));
    const auto conflictReport=session->compareResult();
    const auto conflict=conflictReport.value("transformValidation").toMap();
    QCOMPARE(conflict.value("verdict").toString(),QString("incompatible"));
    QCOMPARE(conflict.value("reason").toString(),QString("bindingConflict"));
    QVERIFY(!conflict.value("promotionEnabled").toBool());
    QVERIFY(conflictReport.value("applicabilityVerdict").toString()!=QString("directApplicable"));
    const auto fault=conflict.value("bindingFault").toMap();
    QVERIFY2(!fault.isEmpty(),"BindingConflict must publish a located fault");
    QVERIFY(fault.value("fault").toString()!=QString("none"));
    QVERIFY(fault.value("witness").toString()=="bindPose"||fault.value("witness").toString()=="clusterLink");
    QFile faultProof(root_+"/r13-fbx-binding-fault.json");QVERIFY(faultProof.open(QIODevice::WriteOnly));
    faultProof.write(QJsonDocument::fromVariant(conflict).toJson());
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13DecoderReordered() {
    try {
    const auto dir=requireFixture("FORMAVIEW_R13_REORDER");QVERIFY(!dir.isEmpty());
    const auto a=readModelDocument(dir+"/base.gltf",{}),b=readModelDocument(dir+"/reordered.gltf",{});
    const auto proof=compareFixedDecoder(a->decoderSnapshot,b->decoderSnapshot);
    QCOMPARE(proof.value("verdict").toString(),QString("equivalent"));
    QCOMPARE(proof.value("mapping").toString(),QString("fullNameBijection"));
    for(double t:{0.,.25,.5,.75,1.}) {
      const auto x=a->worldAt(0,t),y=b->worldAt(0,t);QCOMPARE(x.size(),y.size());
      for(std::size_t i=0;i<x.size();++i)QVERIFY(x[i]==y[x.size()-1-i]);
    }
    for(const auto &file:{"bad-default.gltf","bad-parent.gltf","ambiguous.gltf","bad-binding.gltf"}) {
      const auto bad=readModelDocument(dir+"/"+file,{});
      QCOMPARE(compareFixedDecoder(a->decoderSnapshot,bad->decoderSnapshot).value("verdict").toString(),QString("insufficient"));
    }
    auto *session=qobject_cast<ModelSession*>(desktop_->model());QVERIFY(session);
    const auto cleanup=qScopeGuard([&]{desktop_->clearAsset();});desktop_->openPath(dir+"/base.gltf");
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable()||!session->error().isEmpty(),30000);QVERIFY(session->inspectable());
    session->compareSkeletonWith(dir+"/reordered.gltf");
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy()&&!session->compareResult().isEmpty(),30000);
    QCOMPARE(session->compareResult().value("transformValidation").toMap().value("fixedDecoder").toMap().value("verdict").toString(),QString("equivalent"));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13DecoderCommonCoverage() {
    try {
    const auto dir=requireFixture("FORMAVIEW_R13_REORDER");QVERIFY(!dir.isEmpty());
    const auto a=readModelDocument(dir+"/base.gltf",{}),b=readModelDocument(dir+"/different.gltf",{});
    const auto proof=compareFixedDecoder(a->decoderSnapshot,b->decoderSnapshot);
    QCOMPARE(proof.value("verdict").toString(),QString("insufficient"));
    const auto common=proof.value("commonCoverage").toMap();
    QCOMPARE(common.value("verdict").toString(),QString("sameCommonOverrides"));
    QCOMPARE(common.value("componentCount").toInt(),1);
    QVERIFY(!proof.value("promotionEnabled").toBool());
    QVERIFY(a->worldAt(0,1)[1]!=b->worldAt(0,1)[3]);
    // The condition is identical supplied overrides, not different authored
    // key values. At the shared first key the actual local evaluators agree.
    const auto x=a->worldAt(0,0),y=b->worldAt(0,0);
    for(std::size_t i=0;i<x.size();++i)QVERIFY(x[i]==y[x.size()-1-i]);
    for(const auto &file:{"bad-default.gltf","bad-parent.gltf","ambiguous.gltf","bad-binding.gltf"}) {
      const auto bad=readModelDocument(dir+"/"+file,{});
      QVERIFY(compareFixedDecoder(a->decoderSnapshot,bad->decoderSnapshot).value("commonCoverage").toMap().value("verdict").toString()!=QString("sameCommonOverrides"));
    }
    auto disjoint=std::make_shared<ModelDecoderSnapshot>(*b->decoderSnapshot);
    auto data=std::make_shared<formaview::gltf::GltfAnimationData>(*disjoint->animations);
    data->clips[0].channels[0].path=formaview::gltf::TrackPath::Scale;disjoint->animations=data;
    QCOMPARE(compareFixedDecoder(a->decoderSnapshot,disjoint).value("commonCoverage").toMap().value("reason").toString(),QString("noCommonChannels"));
    std::stop_source stopped;stopped.request_stop();
    QCOMPARE(compareFixedDecoder(a->decoderSnapshot,b->decoderSnapshot,stopped.get_token()).value("verdict").toString(),QString("cancelled"));

    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13DecoderExplicitMapping() {
    try {
    const auto dir=requireFixture("FORMAVIEW_R13_REORDER");QVERIFY(!dir.isEmpty());
    const auto a=readModelDocument(dir+"/base.gltf",{}),b=readModelDocument(dir+"/reordered.gltf",{});
    const auto named=compareFixedDecoder(a->decoderSnapshot,b->decoderSnapshot);
    QCOMPARE(named.value("verdict").toString(),QString("equivalent"));
    std::vector<std::size_t> map(a->decoderSnapshot->nodeNames.size());
    for(const auto &pair:named.value("mappedPairs").toList()){const auto p=pair.toMap();map[p.value("source").toUInt()]=p.value("target").toUInt();}
    // Without names or an explicit contract the permutation is never guessed.
    auto unnamed=std::make_shared<ModelDecoderSnapshot>(*b->decoderSnapshot);
    for(auto &name:unnamed->nodeNames)name.clear();
    auto proof=compareFixedDecoder(a->decoderSnapshot,unnamed);
    QCOMPARE(proof.value("verdict").toString(),QString("insufficient"));
    QCOMPARE(proof.value("reason").toString(),QString("mappingConflict"));
    FixedDecoderOptions options;options.explicitMapping=map;
    proof=compareFixedDecoder(a->decoderSnapshot,unnamed,{},options);
    QCOMPARE(proof.value("verdict").toString(),QString("equivalent"));
    QCOMPARE(proof.value("mapping").toString(),QString("explicitBijection"));
    QCOMPARE(proof.value("mappedPairs").toList().size(),qsizetype(map.size()));
    QVERIFY(!proof.value("promotionEnabled").toBool());
    // Names are ignored once a contract is supplied: contradictory names change nothing.
    auto misnamed=std::make_shared<ModelDecoderSnapshot>(*b->decoderSnapshot);
    for(std::size_t i=0;i<misnamed->nodeNames.size();++i)misnamed->nodeNames[i]=QStringLiteral("x%1").arg(i);
    QCOMPARE(compareFixedDecoder(a->decoderSnapshot,misnamed,{},options).value("verdict").toString(),QString("equivalent"));
    // A wrong but well-formed bijection is rejected by the same default/parent proof.
    auto wrong=options;std::swap(wrong.explicitMapping[0],wrong.explicitMapping[1]);
    QCOMPARE(compareFixedDecoder(a->decoderSnapshot,unnamed,{},wrong).value("verdict").toString(),QString("insufficient"));
    QVERIFY(compareFixedDecoder(a->decoderSnapshot,unnamed,{},wrong).value("reason").toString()!=QString("exactMappedDecodedProgram"));
    // Malformed contracts are never repaired: duplicate, out of range, wrong size, empty entries.
    for(int kind=0;kind<3;++kind) {
      auto bad=options;
      if(kind==0)bad.explicitMapping[1]=bad.explicitMapping[0];
      else if(kind==1)bad.explicitMapping[0]=map.size()+10;
      else bad.explicitMapping.pop_back();
      proof=compareFixedDecoder(a->decoderSnapshot,unnamed,{},bad);
      QCOMPARE(proof.value("verdict").toString(),QString("insufficient"));
      QCOMPARE(proof.value("reason").toString(),QString("invalidExplicitMapping"));
    }
    // Duplicate names stay unresolved against a reordered file without a contract (identity fallback needs byte-identical metadata); a supplied identity contract is an explicit statement, not inference.
    const auto amb=readModelDocument(dir+"/ambiguous.gltf",{});
    QVERIFY(compareFixedDecoder(amb->decoderSnapshot,a->decoderSnapshot).value("verdict").toString()!=QString("equivalent"));
    FixedDecoderOptions identity;for(std::size_t i=0;i<amb->decoderSnapshot->nodeNames.size();++i)identity.explicitMapping.push_back(i);
    proof=compareFixedDecoder(amb->decoderSnapshot,amb->decoderSnapshot,{},identity);
    QCOMPARE(proof.value("verdict").toString(),QString("equivalent"));
    QCOMPARE(proof.value("mapping").toString(),QString("explicitBijection"));
    auto swapped=identity;std::swap(swapped.explicitMapping[0],swapped.explicitMapping[1]);
    QCOMPARE(compareFixedDecoder(amb->decoderSnapshot,amb->decoderSnapshot,{},swapped).value("verdict").toString(),QString("insufficient"));
    std::stop_source stopped;stopped.request_stop();
    QCOMPARE(compareFixedDecoder(a->decoderSnapshot,unnamed,stopped.get_token(),options).value("verdict").toString(),QString("cancelled"));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13DecoderForcedOverrideDefaults() {
    try {
    const auto dir=requireFixture("FORMAVIEW_R13_REORDER");QVERIFY(!dir.isEmpty());
    const auto a=readModelDocument(dir+"/base.gltf",{}),b=readModelDocument(dir+"/bad-default.gltf",{});
    // bad-default differs only in the Joint translation default, and the sole clip overrides that exact group.
    const auto proof=compareFixedDecoder(a->decoderSnapshot,b->decoderSnapshot);
    QCOMPARE(proof.value("verdict").toString(),QString("insufficient"));
    QCOMPARE(proof.value("reason").toString(),QString("mappedDefaultOrParentConflict"));
    QVERIFY(!proof.contains("commonCoverage")); // the strict exact-default conclusion is unchanged
    QVERIFY(!proof.value("promotionEnabled").toBool());
    const auto forced=proof.value("forcedOverrideCoverage").toMap();
    QCOMPARE(forced.value("verdict").toString(),QString("sameCommonOverridesDeadDefaults"));
    QCOMPARE(forced.value("reason").toString(),QString("deadDefaultsUnobservable"));
    QCOMPARE(forced.value("componentCount").toInt(),1);
    QCOMPARE(forced.value("deadDefaults").toList().size(),qsizetype(1));
    QVERIFY(!forced.value("authoredActionsEquivalent").toBool());
    QVERIFY(!forced.value("clipPairAligned").toBool());
    QVERIFY(!forced.value("promotionEnabled").toBool());
    // Independent evidence that the dead default is not observable through the real evaluator.
    const auto named=compareFixedDecoder(a->decoderSnapshot,a->decoderSnapshot);
    QCOMPARE(named.value("verdict").toString(),QString("equivalent"));
    const auto joint=std::find(b->decoderSnapshot->nodeNames.begin(),b->decoderSnapshot->nodeNames.end(),QStringLiteral("Joint"))-b->decoderSnapshot->nodeNames.begin();
    const auto jointSource=std::find(a->decoderSnapshot->nodeNames.begin(),a->decoderSnapshot->nodeNames.end(),QStringLiteral("Joint"))-a->decoderSnapshot->nodeNames.begin();
    for(double t:{0.,.3,.5,1.}) {
      const auto x=a->worldAt(0,t),y=b->worldAt(0,t);QVERIFY(x[static_cast<std::size_t>(jointSource)]==y[static_cast<std::size_t>(joint)]);
    }
    // Negative controls: every case leaves the default observable and must not earn the dead-default conclusion.
    const auto edit=[&](auto mutate){auto s=std::make_shared<ModelDecoderSnapshot>(*b->decoderSnapshot);mutate(*s);return s;};
    const auto localOffset=[&](qsizetype node){return qsizetype(8)+node*192+8;};
    const auto putFloat=[&](ModelDecoderSnapshot &s,qsizetype node,qsizetype field,float value){
      std::memcpy(s.metadata.data()+localOffset(node)+field,&value,sizeof(value));};
    const auto expectObservable=[&](const std::shared_ptr<ModelDecoderSnapshot> &changed,const char *label){
      const auto r=compareFixedDecoder(a->decoderSnapshot,changed);
      QVERIFY2(r.value("verdict").toString()==QString("insufficient"),label);
      QVERIFY2(r.value("forcedOverrideCoverage").toMap().value("verdict").toString()!=QString("sameCommonOverridesDeadDefaults"),label);
    };
    expectObservable(edit([&](auto &s){putFloat(s,joint,92,.25f);}),"rotation default of an animated node is read by the evaluator");
    expectObservable(edit([&](auto &s){putFloat(s,joint,108,2.f);}),"scale default is read by the evaluator");
    const auto quaternion=std::find(b->decoderSnapshot->nodeNames.begin(),b->decoderSnapshot->nodeNames.end(),QStringLiteral("QuaternionFrame"))-b->decoderSnapshot->nodeNames.begin();
    expectObservable(edit([&](auto &s){putFloat(s,quaternion,80,5.f);}),"unanimated node default differs");
    expectObservable(edit([&](auto &s){
      auto data=std::make_shared<formaview::gltf::GltfAnimationData>(*s.animations);
      data->clips.push_back(formaview::gltf::AnimationClip{"idle",0,1,{}});s.animations=data;}),"a second clip that leaves the node unanimated reads its static local");
    expectObservable(edit([&](auto &s){
      auto data=std::make_shared<formaview::gltf::GltfAnimationData>(*s.animations);
      data->clips[0].channels[0].path=formaview::gltf::TrackPath::Scale;s.animations=data;}),"the overriding group is no longer the differing group");
    expectObservable(edit([&](auto &s){
      auto data=std::make_shared<formaview::gltf::GltfAnimationData>(*s.animations);
      data->clips[0].channels[0].times.clear();data->clips[0].channels[0].values.clear();s.animations=data;}),"an empty channel is skipped by the evaluator and forces nothing");
    expectObservable(edit([&](auto &s){
      auto data=std::make_shared<formaview::gltf::GltfAnimationData>(*s.animations);
      data->clips[0].channels[0].values.pop_back();s.animations=data;}),"malformed channel shape does not force a group");
    // Parent topology and bindings are never relaxed.
    for(const auto &file:{"bad-parent.gltf","bad-binding.gltf"}) {
      const auto bad=readModelDocument(dir+"/"+file,{});
      const auto r=compareFixedDecoder(a->decoderSnapshot,bad->decoderSnapshot);
      QCOMPARE(r.value("verdict").toString(),QString("insufficient"));
      QVERIFY(!r.contains("forcedOverrideCoverage"));
    }
    // Identical defaults never claim the dead-default conclusion.
    QVERIFY(!compareFixedDecoder(a->decoderSnapshot,a->decoderSnapshot).contains("forcedOverrideCoverage"));
    std::stop_source stopped;stopped.request_stop();
    QCOMPARE(compareFixedDecoder(a->decoderSnapshot,b->decoderSnapshot,stopped.get_token()).value("verdict").toString(),QString("cancelled"));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13DecoderPressure() {
    namespace gl=formaview::gltf;
    // Synthetic chain snapshots exercise cancellation and every budget without a huge fixture.
    const auto build=[](std::size_t n,std::size_t bindings,std::size_t channelsPerNode){
      auto s=std::make_shared<ModelDecoderSnapshot>();
      QByteArray m;const auto put=[&](const auto &v){m.append(reinterpret_cast<const char*>(&v),sizeof(v));};
      put(n);
      for(std::size_t i=0;i<n;++i){const std::int64_t parent=i?static_cast<std::int64_t>(i-1):-1;put(parent);m.append(QByteArray(184,'\0'));
        s->nodeNames.push_back(QStringLiteral("n%1").arg(i));}
      put(bindings);
      for(std::size_t k=0;k<bindings;++k){const std::size_t instance=k/n,joint=k%n;put(instance);put(joint);m.append(QByteArray(128,'\0'));}
      s->metadata=m;s->sourceSha="synthetic";
      auto data=std::make_shared<gl::GltfAnimationData>();data->node_count=static_cast<std::uint32_t>(n);
      gl::AnimationClip clip;clip.name="c";clip.start=0;clip.end=1;
      for(std::size_t i=0;i<n;++i)for(std::size_t p=0;p<channelsPerNode;++p){
        gl::AnimationChannel c;c.node_index=static_cast<std::uint32_t>(i);c.path=static_cast<gl::TrackPath>(p);c.interpolation=gl::Interpolation::Linear;
        c.components=p==1?4:3;c.times={0,1};c.values.assign(2*c.components,double(i%7)*.1);clip.channels.push_back(std::move(c));}
      data->clips.push_back(std::move(clip));s->animations=data;return s;};
    QElapsedTimer phase;phase.start();
    const auto big=build(24000,0,3);const auto same=std::make_shared<ModelDecoderSnapshot>(*big);
    QCOMPARE(compareFixedDecoder(big,same).value("verdict").toString(),QString("equivalent"));
    int cancelled=0,finished=0;
    QElapsedTimer full;full.start();
    QCOMPARE(compareFixedDecoder(big,same).value("verdict").toString(),QString("equivalent"));
    const auto fullMicros=std::max<qint64>(full.nsecsElapsed()/1000,1000);
    for(int k=0;k<32;++k) {
      std::stop_source source;
      // Spread stop requests over 0..1.5x the measured uncancelled duration so both outcomes occur.
      const auto delay=static_cast<qint64>(fullMicros*1.5*k/31.0);
      std::thread requester([&]{std::this_thread::sleep_for(std::chrono::microseconds(delay));source.request_stop();});
      const auto r=compareFixedDecoder(big,same,source.get_token());requester.join();
      const auto verdict=r.value("verdict").toString();
      QVERIFY2(verdict=="cancelled"||verdict=="equivalent",qPrintable(verdict+"/"+r.value("reason").toString()));
      if(verdict=="cancelled"){++cancelled;QVERIFY(!r.contains("commonCoverage")||r.value("reason").toString()=="cancelled");}else ++finished;
    }
    QCOMPARE(cancelled+finished,32);
    qInfo()<<"P35 pressure cancel stress: cancelled"<<cancelled<<"finished"<<finished<<"of 32 randomized stop times; full compare"<<fullMicros<<"us; setup+stress"<<phase.elapsed()<<"ms";
    // Budgets are only ever tightened by callers; default limits stay in force.
    const auto tiny=build(64,0,3);const auto tinyCopy=std::make_shared<ModelDecoderSnapshot>(*tiny);
    FixedDecoderOptions tight;tight.channelBudget=100;
    auto r=compareFixedDecoder(tiny,tinyCopy,{},tight);
    QCOMPARE(r.value("verdict").toString(),QString("insufficient"));QCOMPARE(r.value("reason").toString(),QString("budgetExceeded"));
    tight=FixedDecoderOptions{};tight.scalarBudget=500;
    r=compareFixedDecoder(tiny,tinyCopy,{},tight);
    QCOMPARE(r.value("verdict").toString(),QString("insufficient"));QCOMPARE(r.value("reason").toString(),QString("budgetExceeded"));
    FixedDecoderOptions loose;loose.channelBudget=std::numeric_limits<std::size_t>::max();loose.scalarBudget=std::numeric_limits<std::size_t>::max();
    QCOMPARE(compareFixedDecoder(tiny,tinyCopy,{},loose).value("verdict").toString(),QString("equivalent"));
    qInfo()<<"P35 pressure budgets done at"<<phase.elapsed()<<"ms";
    // Hard structural caps: nodes 65536 and bindings 262144.
    const auto tooManyNodes=build(65537,0,0);
    QCOMPARE(compareFixedDecoder(tooManyNodes,tooManyNodes).value("reason").toString(),QString("invalidSnapshot"));
    const auto tooManyBindings=build(600,262145,0);
    QCOMPARE(compareFixedDecoder(tooManyBindings,tooManyBindings).value("reason").toString(),QString("invalidSnapshot"));
    const auto atLimit=build(600,262144,0);
    QCOMPARE(compareFixedDecoder(atLimit,atLimit).value("verdict").toString(),QString("equivalent"));
    qInfo()<<"P35 pressure structural caps done at"<<phase.elapsed()<<"ms";
    // Trailing garbage, truncation and duplicate channel targets are corruption, never silently accepted.
    auto trailing=std::make_shared<ModelDecoderSnapshot>(*tiny);trailing->metadata.append('x');
    QCOMPARE(compareFixedDecoder(tiny,trailing).value("verdict").toString(),QString("insufficient"));
    auto truncated=std::make_shared<ModelDecoderSnapshot>(*tiny);truncated->metadata.chop(3);
    QCOMPARE(compareFixedDecoder(tiny,truncated).value("verdict").toString(),QString("insufficient"));
    auto duplicate=std::make_shared<ModelDecoderSnapshot>(*tiny);
    auto data=std::make_shared<gl::GltfAnimationData>(*duplicate->animations);data->clips[0].channels.push_back(data->clips[0].channels[0]);duplicate->animations=data;
    QCOMPARE(compareFixedDecoder(tiny,duplicate).value("verdict").toString(),QString("insufficient"));
  }
  void modelR13DecoderStalePublication() {
    try {
    const auto dir=requireFixture("FORMAVIEW_R13_REORDER");QVERIFY(!dir.isEmpty());
    auto *session=qobject_cast<ModelSession*>(desktop_->model());QVERIFY(session);
    const auto cleanup=qScopeGuard([&]{desktop_->clearAsset();});
    for(int round=0;round<9;++round) {
      desktop_->openPath(dir+"/base.gltf");
      QTRY_VERIFY_WITH_TIMEOUT(session->inspectable()||!session->error().isEmpty(),30000);QVERIFY(session->inspectable());
      session->compareSkeletonWith(dir+"/reordered.gltf");
      QVERIFY(session->compareBusy());
      switch(round%3) {
        case 0:desktop_->clearAsset();break;
        case 1:desktop_->openPath(dir+"/different.gltf");
          // Desktop::openPath is asynchronous; the old document stays current (and may legitimately publish)
          // until the new asset lands and clear() supersedes it. Assert only after the landing.
          QTRY_VERIFY_WITH_TIMEOUT(session->path()==dir+"/different.gltf"&&(session->inspectable()||!session->error().isEmpty()),30000);
          break;
        default:QTest::qWait(round);desktop_->clearAsset();break;
      }
      QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy(),30000);
      QVERIFY2(session->compareResult().isEmpty(),"a superseded comparison must not publish");
      QVERIFY(session->compareError().isEmpty());
    }
    desktop_->openPath(dir+"/base.gltf");
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable()||!session->error().isEmpty(),30000);QVERIFY(session->inspectable());
    session->compareSkeletonWith(dir+"/reordered.gltf");
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy()&&!session->compareResult().isEmpty(),30000);
    QCOMPARE(session->compareResult().value("transformValidation").toMap().value("fixedDecoder").toMap().value("verdict").toString(),QString("equivalent"));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelFbxDialectOracle() {
    try {
    // Autodesk FBX SDK 2020.2 EvaluateGlobalTransform is the oracle (p35-dialect). 48 chains:
    // 3 inheritance types x uniform/non-uniform root scale x plain/pivot+pre/post x +/- scale x 2 rotation orders.
    const auto dir=requireFixture("FORMAVIEW_FBX_DIALECT");QVERIFY(!dir.isEmpty());
    const auto expanded=requireFixture("FORMAVIEW_FBX_DIALECT_EXTRA").split(';',Qt::SkipEmptyParts);
    QCOMPARE(expanded.size(),qsizetype(3));
    QStringList dirs{dir};dirs.append(expanded);
    for(int domain=0;domain<dirs.size();++domain) {
    const auto current=dirs[domain];
    QFile oracle(current+"/oracle.txt");QVERIFY(oracle.open(QIODevice::ReadOnly));
    QMap<QString,double> worst;QMap<QString,int> samples;QHash<QString,std::shared_ptr<formaview::skeletal::FbxDocument>> documents;
    while(!oracle.atEnd()) {
      const auto parts=QString::fromUtf8(oracle.readLine()).trimmed().split(' ',Qt::SkipEmptyParts);
      if(parts.isEmpty())continue;
      QCOMPARE(parts.size(),19);
      const auto file=parts[0];const double seconds=parts[1].toDouble();
      auto &document=documents[file];
      if(!document)document=std::make_shared<formaview::skeletal::FbxDocument>(formaview::skeletal::FbxDocument::read(std::filesystem::path((current+"/"+file).toStdWString())));
      const auto pose=document->evaluate(0,seconds);std::size_t at=0;
      while(at<document->data().nodes.size()&&QString::fromStdString(document->data().nodes[at].source.original_name)!=parts[2])++at;
      QVERIFY(at<pose.world.size());
      const auto parent=document->data().nodes[at].parent;
      const auto chained=parent?formaview::skeletal::multiply(pose.world[*parent],pose.local[at]):pose.local[at];
      for(std::size_t k=0;k<16;++k)QVERIFY(std::abs(chained[k]-pose.world[at][k])<=1e-7);
      const auto &node=document->data().nodes[at];
      const auto rest=parent?formaview::skeletal::multiply(document->data().nodes[*parent].default_world,node.default_local):node.default_local;
      for(std::size_t k=0;k<16;++k)QVERIFY(std::abs(rest[k]-node.default_world[k])<=1e-7);
      double error=0;for(int c=0;c<4;++c)for(int r=0;r<4;++r)error=std::max(error,std::abs(parts[3+c*4+r].toDouble()-pose.world[at][static_cast<std::size_t>(r*4+c)]));
      worst[file]=std::max(worst.value(file),error);++samples[file];
    }
    QCOMPARE(worst.size(),qsizetype(domain==0?48:(domain==2?1728:576)));
    int matched=0,diverged=0;QJsonArray rows;
    for(auto it=worst.cbegin();it!=worst.cend();++it) {
      QCOMPARE(samples.value(it.key()),15);
      const bool valid=it.value()<=1e-7;
      if(valid)++matched;else ++diverged;
      rows.append(QJsonObject{{"file",it.key()},{"maxError",it.value()},{"matched",valid}});
    }
    QFile proof(root_+"/fbx-dialect-oracle-"+QString::number(domain)+".json");QVERIFY(proof.open(QIODevice::WriteOnly));proof.write(QJsonDocument(rows).toJson());proof.close();
    QCOMPARE(diverged,0);QCOMPARE(matched,worst.size());
    }
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13DecoderPublication() {
    try {
    const auto file=requireFixture("FORMAVIEW_R13_SAMPLES")+"/reach-a.gltf";
    auto *session=qobject_cast<ModelSession*>(desktop_->model());QVERIFY(session);
    const auto cleanup=qScopeGuard([&]{desktop_->clearAsset();});
    desktop_->openPath(file);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable()||!session->error().isEmpty(),30000);
    QVERIFY(session->inspectable());session->compareSkeletonWith(file);
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy()&&!session->compareResult().isEmpty(),30000);
    const auto proof=session->compareResult().value("transformValidation").toMap().value("fixedDecoder").toMap();
    QCOMPARE(proof.value("verdict").toString(),QString("equivalent"));
    QCOMPARE(proof.value("domain").toString(),QString("fixedDecoderProgram"));
    QVERIFY(!proof.value("promotionEnabled").toBool());
    const auto doc=readModelDocument(file,{});QVERIFY(doc->decoderSnapshot);
    for(int kind=0;kind<8;++kind) {
      auto changed=std::make_shared<ModelDecoderSnapshot>(*doc->decoderSnapshot);
      auto data=std::make_shared<formaview::gltf::GltfAnimationData>(*changed->animations);
      QVERIFY(!data->clips.empty());QVERIFY(!data->clips[0].channels.empty());
      auto &channel=data->clips[0].channels[0];QVERIFY(!channel.values.empty());QVERIFY(!channel.times.empty());
      switch(kind) {
        case 0:channel.values[0]+=1;break;
        case 1:channel.times[0]+=.25;break;
        case 2:channel.node_index+=1;break;
        case 3:channel.components+=1;break;
        case 4:channel.interpolation=channel.interpolation==formaview::gltf::Interpolation::Step?formaview::gltf::Interpolation::Linear:formaview::gltf::Interpolation::Step;break;
        case 5:data->clips.pop_back();break;
        case 6:changed->metadata.append("different parent/default/bind program");break;
        case 7:data->node_count+=1;break;
      }
      changed->animations=data;
      QCOMPARE(compareFixedDecoder(doc->decoderSnapshot,changed).value("verdict").toString(),QString("insufficient"));
    }
    QCOMPARE(compareFixedDecoder({},doc->decoderSnapshot).value("reason").toString(),QString("missingEvidence"));

    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelR13FormatComparison() {
    try {
    namespace tv=formaview::skeletal::transform;
    const auto folder=requireFixture("FORMAVIEW_R13_SAMPLES");
    QVERIFY(!folder.isEmpty());
    const auto file=folder+"/reach-a.gltf", other=folder+"/reach-b.gltf";
    QVERIFY(QFileInfo::exists(file));QVERIFY(QFileInfo::exists(other));
    auto *session=qobject_cast<ModelSession*>(desktop_->model());QVERIFY(session);
    const auto cleanup=qScopeGuard([&]{desktop_->clearAsset();});
    desktop_->openPath(file);
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable()||!session->error().isEmpty(),30000);
    QVERIFY2(session->inspectable(),qPrintable(session->error()));
    QVERIFY2(session->hasComparableSkeleton(),"glTF must expose its full-node comparison entry");
    const auto a=readModelDocument(file,{}),b=readModelDocument(other,{});
    const auto ea=a->transformEvidence({}),eb=b->transformEvidence({});
    QVERIFY(ea.nativeSkinBindings.has_value());QCOMPARE(ea.nativeSkinBindings->size(),std::size_t(2));
    QVERIFY(ea.nodes[3].restMatrix.has_value());QVERIFY(!ea.nodes[3].restLocal.has_value());
    std::vector<tv::Pair> pairs;for(std::size_t i=0;i<ea.nodes.size();++i)pairs.push_back({i,i});
    QCOMPARE(tv::validate(ea,eb,pairs).verdict,tv::Verdict::Compatible);
    // Independent analytic oracle authored with the fixture, not product output.
    QFile oracleFile(folder+"/oracle.json");QVERIFY(oracleFile.open(QIODevice::ReadOnly));
    const auto files=QJsonDocument::fromJson(oracleFile.readAll()).object().value("files").toArray();
    int compared=0;double maxError=0;
    for(const auto &entry:files) {
      const auto object=entry.toObject();const auto doc=readModelDocument(folder+"/"+object.value("file").toString(),{});
      const auto evidence=doc->transformEvidence({});QVERIFY(evidence.nativeSkinBindings.has_value());
      QCOMPARE(doc->meshes.size(),std::size_t(1));QCOMPARE(doc->meshes[0].raw.size(),std::size_t(8));
      for(const auto &sample:object.value("samples").toArray()) {
        const auto sampleObject=sample.toObject();const auto worlds=doc->worldAt(0,sampleObject.value("time").toDouble());
        const auto expected=sampleObject.value("positions").toArray();QCOMPARE(expected.size(),8);
        for(std::size_t v=0;v<8;++v) {
          const auto &binding=evidence.nativeSkinBindings->at(v<4?0:1);
          const auto &point=doc->meshes[0].raw[v];const double p[4]={point.x,point.y,point.z,1};
          double local[4]{};for(int r=0;r<4;++r)for(int c=0;c<4;++c)local[r]+=binding.inverseBind[static_cast<std::size_t>(c*4+r)]*p[c];
          const auto values=expected[static_cast<qsizetype>(v)].toArray();
          for(int r=0;r<3;++r) {
            double value=0;for(int c=0;c<4;++c)value+=worlds[binding.joint][static_cast<std::size_t>(r*4+c)]*local[c];
            const double error=std::abs(value-values[r].toDouble());maxError=std::max(maxError,error);QVERIFY(error<=1e-7);++compared;
          }
        }
      }
    }
    qInfo()<<"R13 analytic glTF coordinates"<<compared<<"max error"<<maxError;
    const auto bad=readModelDocument(folder+"/wrong-bind.gltf",{})->transformEvidence({});
    QCOMPARE(tv::validate(ea,bad,pairs).reason,tv::Reason::BindingConflict);
    session->compareSkeletonWith(other);
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy()&&(!session->compareResult().isEmpty()||!session->compareError().isEmpty()),30000);
    QVERIFY2(session->compareError().isEmpty(),qPrintable(session->compareError()));
    const auto report=session->compareResult();
    QCOMPARE(report.value("applicabilityVerdict").toString(),QString("compatibleNotDrivable"));
    QCOMPARE(report.value("structureVerdict").toString(),QString("structuralDirect"));
    QCOMPARE(report.value("transformValidation").toMap().value("verdict").toString(),QString("compatible"));
    QFile proof(root_+"/r13-gltf-proof.json");QVERIFY(proof.open(QIODevice::WriteOnly));
    proof.write(QJsonDocument::fromVariant(report).toJson());
    session->compareSkeletonWith(folder+"/wrong-bind.gltf");
    QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy()&&(!session->compareResult().isEmpty()||!session->compareError().isEmpty()),30000);
    QVERIFY2(session->compareError().isEmpty(),qPrintable(session->compareError()));
    QCOMPARE(session->compareResult().value("applicabilityVerdict").toString(),QString("notApplicable"));
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelTransformEvidenceAdapters() {
    try {
    namespace tv = formaview::skeletal::transform;
    const auto current=requireFixture("FORMAVIEW_ANIMATION_TARGET");
    QVERIFY(QFileInfo::exists(current));
    const auto fbx=formaview::skeletal::FbxDocument::read(std::filesystem::path(current.toStdWString()));
    const auto f=fbx.transform_evidence();
    QCOMPARE(f.sha256,fbx.data().source.identity.sha256);
    QCOMPARE(f.nodes.size(),fbx.data().nodes.size());
    QVERIFY(f.fullNodeDomain);
    QVERIFY2(std::all_of(f.nodes.begin(),f.nodes.end(),[](const auto &n){return n.evaluation.has_value();}), "R13 must represent native FBX inheritance and declared default rotation semantics");
    QVERIFY(f.coordinates.has_value());
    QCOMPARE(f.coordinates->metresPerUnit,fbx.data().metres_per_unit);
    QVERIFY(!f.bindings.has_value()); // Cloud has skin; current pose is not bind proof.
    for (std::size_t i=0;i<f.nodes.size();++i) {
      QCOMPARE(f.nodes[i].fileIndex,static_cast<std::uint32_t>(i));
      QVERIFY(f.nodes[i].restLocal.has_value());
      QCOMPARE(f.nodes[i].parent.has_value(),fbx.data().nodes[i].parent.has_value());
      if (f.nodes[i].parent) QCOMPARE(*f.nodes[i].parent,*fbx.data().nodes[i].parent);
    }
    std::stop_source cancelled; cancelled.request_stop();
    QVERIFY_THROWS_EXCEPTION(formaview::skeletal::Failure, (void)fbx.transform_evidence(cancelled.get_token()));
    QTemporaryDir temp(root_+"/r13-evidence-XXXXXX");
    QVERIFY(temp.isValid());
    const auto file=temp.filePath("mesh.gltf");
    const auto binary=temp.filePath("mesh.bin");
    const QByteArray json=R"({"asset":{"version":"2.0"},"buffers":[{"uri":"mesh.bin","byteLength":36}],"bufferViews":[{"buffer":0,"byteLength":36}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],"nodes":[{"name":"Root","mesh":0}],"scenes":[{"nodes":[0]}],"scene":0})";
    QFile jf(file); QVERIFY(jf.open(QIODevice::WriteOnly)); QCOMPARE(jf.write(json),json.size()); jf.close();
    float positions[9]={0,0,0,1,0,0,0,1,0};
    const auto writePositions=[&] {
      QFile bf(binary); QVERIFY(bf.open(QIODevice::WriteOnly));
      QCOMPARE(bf.write(reinterpret_cast<const char *>(positions),sizeof(positions)),qint64(sizeof(positions)));
    };
    writePositions();
    const auto a=readModelDocument(file,{});
    QVERIFY(a->transformEvidence);
    const auto ea=a->transformEvidence({});
    QVERIFY(ea.fullNodeDomain); QCOMPARE(ea.nodes.size(),std::size_t(1));
    QVERIFY(ea.coordinates.has_value()); QCOMPARE(ea.coordinates->metresPerUnit,1.);
    QVERIFY(ea.bindings.has_value()); QVERIFY(ea.bindings->empty());
    QVERIFY(ea.nodes[0].evaluation.has_value());
    const std::vector<tv::Pair> pairs{{0,0}};
    QCOMPARE(tv::validate(ea,ea,pairs).verdict,tv::Verdict::Compatible);
    // Same JSON, different external buffer: must not share an identity proof.
    positions[3]=0.5f; writePositions();
    const auto b=readModelDocument(file,{}); const auto eb=b->transformEvidence({});
    QCOMPARE(a->hash,b->hash); QVERIFY(ea.sha256!=eb.sha256);
    QCOMPARE(a->transformEvidence({}).sha256,ea.sha256); // Immutable snapshot.
    QVERIFY_THROWS_EXCEPTION(formaview::skeletal::Failure, (void)a->transformEvidence(cancelled.get_token()));
    // Static matrices retain their raw representation; no TRS decomposition.
    const auto matrixJson=QByteArray(json).replace("\"mesh\":0}","\"mesh\":0,\"matrix\":[1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]}");
    QVERIFY(matrixJson!=json);
    QVERIFY(jf.open(QIODevice::WriteOnly|QIODevice::Truncate)); QCOMPARE(jf.write(matrixJson),matrixJson.size()); jf.close();
    const auto matrixDoc=readModelDocument(file,{}); const auto matrixEvidence=matrixDoc->transformEvidence({});
    QVERIFY(!matrixEvidence.nodes[0].restLocal.has_value());
    QVERIFY(matrixEvidence.nodes[0].restMatrix.has_value());
    QCOMPARE(tv::validate(matrixEvidence,matrixEvidence,pairs).verdict,tv::Verdict::Compatible);
    QFile proof(root_+"/r13-adapter-proof.json"); QVERIFY(proof.open(QIODevice::WriteOnly));
    proof.write(QJsonDocument(QJsonObject{{"fbxSha",QString::fromStdString(f.sha256)},
        {"fbxNodes",static_cast<int>(f.nodes.size())},{"fbxUnits",f.coordinates->metresPerUnit},
        {"gltfMainSha",a->hash},{"gltfEvidenceA",QString::fromStdString(ea.sha256)},
        {"gltfEvidenceB",QString::fromStdString(eb.sha256)},
        {"crossFileRealPositive",false}}).toJson());
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelSkeletonCompareIdentityRule() {
    try {
    // R13 conservative rule (CR04): identical source content is the only
    // sufficient transform-identity proof, so a self-compare must reach
    // directApplicable, and a structuralDirect compare against a different
    // file must remain structureOnly - never directApplicable on structure
    // alone.
    const auto current =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_TARGET"));
    const auto other =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_EXTERNAL"));
    if (!current.exists() || !other.exists()) {
      QSKIP("Set FORMAVIEW_ANIMATION_TARGET and FORMAVIEW_ANIMATION_EXTERNAL");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    // QTRY_* macros expand to a plain `return;`, so this helper cannot
    // return the result map itself.
    const auto compare = [&](const QFileInfo &against, QVariantMap &out) {
      session->compareSkeletonWith(against.absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy() &&
                                   (session->compareResult().size() > 1 ||
                                    !session->compareError().isEmpty()),
                               30000);
      QVERIFY2(session->compareError().isEmpty(),
               qPrintable(session->compareError()));
      out = session->compareResult();
    };
    desktop_->openPath(current.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() ||
                                 !session->error().isEmpty(),
                             30000);
    QVERIFY2(session->inspectable(), qPrintable(session->error()));
    QVERIFY(session->hasComparableSkeleton());
    QVariantMap self;
    compare(current, self);
    QCOMPARE(self.value("structureVerdict").toString(),
             QStringLiteral("structuralDirect"));
    QCOMPARE(self.value("applicabilityVerdict").toString(),
             QStringLiteral("directApplicable"));
    const auto evidence = self.value("transformValidation").toMap();
    QVERIFY2(!evidence.isEmpty(), "R13 worker must publish source-backed transform diagnostics");
    QCOMPARE(evidence.value("verdict").toString(), QStringLiteral("compatible"));
    QCOMPARE(evidence.value("reason").toString(), QStringLiteral("identity"));
    QCOMPARE(evidence.value("sourceSha").toString(), evidence.value("targetSha").toString());
    QVERIFY(!evidence.value("promotionEnabled").toBool());
    QVERIFY(evidence.value("nodesA").toInt() > 0);
    QVariantMap cross;
    compare(other, cross);
    // Different source content can never supply the transform-identity
    // proof, whatever the structure outcome is (this pair compares as
    // "partial" -> trialOnly).
    QVERIFY2(cross.value("applicabilityVerdict").toString() !=
                 QStringLiteral("directApplicable"),
             "Cross-file compare must not claim direct applicability");
    if (cross.value("structureVerdict").toString() == "structuralDirect")
      QCOMPARE(cross.value("applicabilityVerdict").toString(),
               QStringLiteral("structureOnly"));
    QVERIFY(!cross.value("transformValidation").toMap().isEmpty());
    QVERIFY(!cross.value("transformValidation").toMap().value("promotionEnabled").toBool());
    QFile proof(root_+"/r13-comparison-proof.json"); QVERIFY(proof.open(QIODevice::WriteOnly));
    proof.write(QJsonDocument(QJsonObject{{"self",QJsonObject::fromVariantMap(self)},
                                        {"cross",QJsonObject::fromVariantMap(cross)}}).toJson());
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void modelSkeletonCompareTiming() {
    try {
    // M07 budget: skeleton compare is P95 <= 200 ms once data is ready; parse
    // (worker), engine+rows (GUI thread) and end-to-end are recorded apart.
    const auto current =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_TARGET"));
    const auto other =
        QFileInfo(requireFixture("FORMAVIEW_ANIMATION_EXTERNAL"));
    if (!current.exists() || !other.exists()) {
      QSKIP("Set FORMAVIEW_ANIMATION_TARGET and FORMAVIEW_ANIMATION_EXTERNAL");
      return;
    }
    auto *session = qobject_cast<ModelSession *>(desktop_->model());
    QVERIFY(session);
    const auto restore = qScopeGuard([&] { desktop_->clearAsset(); });
    desktop_->openPath(current.absoluteFilePath());
    QTRY_VERIFY_WITH_TIMEOUT(session->inspectable() ||
                                 !session->error().isEmpty(),
                             30000);
    QVERIFY2(session->inspectable(), qPrintable(session->error()));
    QVERIFY(session->hasComparableSkeleton());
    std::vector<double> readMs, guiMs, totalMs;
    int bonesA = 0, bonesB = 0;
    constexpr int rounds = 20;
    for (int i = 0; i < rounds; ++i) {
      session->compareSkeletonWith(
          (i % 2 ? other : current).absoluteFilePath());
      QTRY_VERIFY_WITH_TIMEOUT(!session->compareBusy() &&
                                   (session->compareResult().size() > 1 ||
                                    !session->compareError().isEmpty()),
                               30000);
      QVERIFY2(session->compareError().isEmpty(),
               qPrintable(session->compareError()));
      const auto result = session->compareResult();
      const auto timing = result.value("timing").toMap();
      QVERIFY(timing.contains("guiCompareMs"));
      readMs.push_back(timing.value("readMs").toDouble());
      guiMs.push_back(timing.value("guiCompareMs").toDouble());
      totalMs.push_back(timing.value("endToEndMs").toDouble());
      bonesA = std::max(bonesA, result.value("bonesA").toInt());
      bonesB = std::max(bonesB, result.value("bonesB").toInt());
    }
    const auto p95 = [](std::vector<double> v) {
      std::sort(v.begin(), v.end());
      return v[static_cast<std::size_t>(std::ceil(v.size() * 0.95)) - 1];
    };
    const auto pack = [&](const char *name, const std::vector<double> &v) {
      return QJsonObject{{"stage", name}, {"p95Ms", p95(v)},
                         {"maxMs", *std::max_element(v.begin(), v.end())}};
    };
    evidence_["skeleton_compare_timing"] = QJsonObject{
        {"rounds", rounds}, {"bonesA", bonesA}, {"bonesB", bonesB},
        {"parseWorker", pack("parseWorker", readMs)},
        {"engineAndRowsGui", pack("engineAndRowsGui", guiMs)},
        {"endToEnd", pack("endToEnd", totalMs)},
        {"boundary", "GUI-thread engine+rows excludes parsing; end-to-end includes it. Not input latency."}};
    QVERIFY2(p95(guiMs) <= 200.0, "Engine+rows P95 exceeds the 200 ms budget");
    } catch (const MissingFixture &error) {
      QSKIP(error.what());
    } catch (const std::exception &error) {
      QFAIL(error.what());
    }
  }
  void screenCompatibility() {
    if (workflowHeadless()) QSKIP("Requires real Windows screens");
    auto *workspace = item("workspace");
    QVERIFY(workspace);
    auto *originalScreen = window_->screen();
    const auto originalGeometry = window_->geometry();
    const auto originalLanguage = desktop_->language();
    QObject *help = nullptr;
    for (auto *object : window_->findChildren<QObject *>())
      if (object->property("title").toString() == "FormaView" && object->metaObject()->indexOfMethod("open()") >= 0)
        help = object;
    QVERIFY(help);
    const auto restore = qScopeGuard([&] {
      QMetaObject::invokeMethod(help, "close");
      if (auto *drawer = window_->findChild<QObject *>("fileDrawer"))
        QMetaObject::invokeMethod(drawer, "close");
      desktop_->filter("", 0, 0);
      desktop_->setLanguage(originalLanguage);
      window_->setScreen(originalScreen);
      window_->setGeometry(originalGeometry);
    });
    workspace->setProperty("tasksVisible", false);
    workspace->setProperty("settingsVisible", false);
    workspace->setProperty("conversionVisible", false);
    workspace->setProperty("focusMode", false);
    desktop_->navigate(fixture_);
    QTRY_VERIFY(idle() && desktop_->directory() == fixture_);
    QJsonArray observations;
    int screenIndex = 0;
    for (auto *screen : QGuiApplication::screens()) {
      window_->setScreen(screen);
      window_->resize(1280, 800);
      window_->setPosition(screen->availableGeometry().topLeft() + QPoint(24, 24));
      QTRY_COMPARE(window_->screen(), screen);
      QTRY_VERIFY(window_->isExposed());
      QTest::qWait(100);
      const auto firstSize = window_->size();
      // Keep the initial expanded-client geometry discrepancy as evidence.
      // A second explicit resize tests the settled usable window, as the
      // existing model rail test does; this does not validate the first resize.
      if (firstSize != QSize(1280, 800)) window_->resize(1280, 800);
      QTRY_COMPARE(window_->size(), QSize(1280, 800));
      for (const auto &language : {QString("zh-CN"), QString("en"), QString("zh-TW")}) {
        desktop_->setLanguage(language);
        auto *drawer = window_->findChild<QObject *>("fileDrawer");
        QVERIFY(drawer);
        if (auto *rail = item("fileRail")) {
          QVERIFY(QMetaObject::invokeMethod(rail, "clicked"));
          QTRY_VERIFY(drawer->property("opened").toBool());
        }
        auto *search = item("search");
        QVERIFY(search);
        search->forceActiveFocus();
        QTRY_VERIFY(search->hasActiveFocus());
        QVERIFY(QMetaObject::invokeMethod(search, "selectAll"));
        QInputMethodEvent commit;
        commit.setCommitString("图片");
        QCoreApplication::sendEvent(search, &commit);
        QTRY_COMPARE(desktop_->query(), QString("图片"));
        QTRY_COMPARE(desktop_->count(), 24);
        QTest::keyClick(window_, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(window_, Qt::Key_Backspace);
        QTRY_VERIFY(idle() && desktop_->query().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(drawer, "close"));
        QTRY_VERIFY(!drawer->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(help, "open"));
        QTRY_VERIFY(help->property("opened").toBool());
        QVERIFY(help->property("x").toDouble() >= 0 && help->property("y").toDouble() >= 0);
        QVERIFY(help->property("x").toDouble() + help->property("width").toDouble() <= window_->width());
        QVERIFY(help->property("y").toDouble() + help->property("height").toDouble() <= window_->height());
        QTest::qWait(80);
        const auto capture = captureWindow(window_);
        QVERIFY(!capture.isNull());
        QVERIFY(capture.save(root_ + QString("/screen-%1-help-%2.png").arg(screenIndex).arg(language)));
        observations.append(QJsonObject{{"screen", screen->name()}, {"language", language},
          {"dpr", window_->devicePixelRatio()}, {"logical_width", window_->width()}, {"logical_height", window_->height()},
          {"first_resize_width", firstSize.width()}, {"first_resize_height", firstSize.height()},
          {"available_width", screen->availableGeometry().width()}, {"available_height", screen->availableGeometry().height()},
          {"capture_width", capture.width()}, {"capture_height", capture.height()}});
        QVERIFY(QMetaObject::invokeMethod(help, "close"));
        QTRY_VERIFY(!help->property("visible").toBool());
      }
      ++screenIndex;
    }
    evidence_["screen_compatibility"] = observations;
  }

  void imageViewSurvivesSessionDestruction() {
#ifdef FORMAVIEW_IMAGE_UI
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString pngPath = temp.filePath("view-session-lifetime.png");
    QImage img(64, 64, QImage::Format_RGBA8888);
    img.fill(QColor(40, 120, 200, 180));
    QVERIFY(img.save(pngPath, "PNG"));

    ImageView view;
    view.setSize(QSizeF(320, 240));
    auto session = std::make_unique<ImageSession>();
    view.setSession(session.get());
    session->open(pngPath);
    QTRY_VERIFY_WITH_TIMEOUT(session->available() && !session->busy(), 5000);
    QVERIFY(!view.imageRect().isEmpty());

    // Destroying the session while still attached to ImageView must detach
    // cleanly without null-dereferencing session_ during fit/imageRect/pick,
    // including synchronously inside sessionChanged emitted from destroyed().
    bool sawNullInsideSessionChanged = false;
    bool sawEmptyRectInsideSessionChanged = false;
    QObject::connect(&view, &ImageView::sessionChanged, &view, [&] {
      sawNullInsideSessionChanged = (view.session() == nullptr);
      sawEmptyRectInsideSessionChanged = view.imageRect().isEmpty();
      view.fit();
      QVERIFY(!view.pick(100, 100));
    });
    session.reset();
    QCoreApplication::processEvents();
    QVERIFY(sawNullInsideSessionChanged);
    QVERIFY(sawEmptyRectInsideSessionChanged);
    QVERIFY(view.session() == nullptr);
    QVERIFY(view.imageRect().isEmpty());
    view.fit();
    QVERIFY(!view.pick(100, 100));
    QVERIFY(!view.pinAt(100, 100));
    view.setSize(QSizeF(400, 300));
    QVERIFY(view.imageRect().isEmpty());

    // Self-destruction inside viewChanged() emitted from refresh()->fit() must
    // not dereference a freed ImageView in subsequent update() calls.
    auto victim = std::make_unique<ImageView>();
    QPointer<ImageView> victimGuard(victim.get());
    victim->setSize(QSizeF(320, 240));
    QObject::connect(victim.get(), &ImageView::viewChanged, victim.get(), [&] {
      victim.reset();
    });
    victim->fit();
    QVERIFY(!victimGuard);
#endif
  }

  void imageViewGuardsAndReentrancy() {
#ifdef FORMAVIEW_IMAGE_UI
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString pathA = temp.filePath("guard-a.png");
    const QString pathB = temp.filePath("guard-b.png");
    QImage imgA(64, 64, QImage::Format_RGBA8888);
    imgA.fill(QColor(40, 120, 200, 180));
    QImage imgB(48, 48, QImage::Format_RGBA8888);
    imgB.fill(QColor(200, 90, 50, 255));
    QVERIFY(imgA.save(pathA, "PNG"));
    QVERIFY(imgB.save(pathB, "PNG"));

    auto sessionA = std::make_unique<ImageSession>();
    auto sessionB = std::make_unique<ImageSession>();
    sessionA->open(pathA);
    sessionB->open(pathB);
    QTRY_VERIFY_WITH_TIMEOUT(sessionA->available() && !sessionA->busy() &&
                                 sessionB->available() && !sessionB->busy(),
                             5000);

    ImageView primary;
    primary.setSize(QSizeF(320, 240));
    primary.setSession(sessionA.get());
    ImageView other;
    other.setSize(QSizeF(320, 240));
    other.setSession(sessionB.get());
    QVERIFY(!primary.imageRect().isEmpty());
    QVERIFY(!other.imageRect().isEmpty());

    // alignWith() rejects invalid/empty targets and non-finite/non-positive zoom inputs.
    other.setZoom(2.0);
    primary.alignWith(&other);
    QCOMPARE(primary.zoom(), 2.0);
    QVERIFY(std::isfinite(primary.pan().x()) && std::isfinite(primary.pan().y()));
    const double savedZoom = primary.zoom();
    const QPointF savedPan = primary.pan();
    other.setZoom((std::numeric_limits<double>::quiet_NaN)());
    QCOMPARE(other.zoom(), 2.0);
    primary.alignWith(&other);
    QCOMPARE(primary.zoom(), savedZoom);
    QCOMPARE(primary.pan(), savedPan);
    other.setZoom(0.0);
    other.setZoom(-2.0);
    QVERIFY(std::isfinite(other.zoom()) && other.zoom() > 0.0);
    primary.alignWith(&other);
    QVERIFY(std::isfinite(primary.zoom()) && primary.zoom() > 0.0);
    QVERIFY(std::isfinite(primary.pan().x()) && std::isfinite(primary.pan().y()));
    other.setZoom(2.0);
    primary.alignWith(&other);
    QCOMPARE(primary.zoom(), savedZoom);
    QCOMPARE(primary.pan(), savedPan);

    ImageView emptyView;
    emptyView.setSize(QSizeF(320, 240));
    emptyView.setZoom(3.0);
    emptyView.alignWith(&other);
    QCOMPARE(emptyView.zoom(), 3.0);
    QCOMPARE(emptyView.pan(), QPointF{});
    primary.alignWith(&emptyView);
    QCOMPARE(primary.zoom(), savedZoom);
    QCOMPARE(primary.pan(), savedPan);
    primary.alignWith(nullptr);
    primary.alignWith(&primary);

    // zoomAt() rejects NaN/Inf cursor coordinates and factor without poisoning pan_.
    primary.zoomAt(1.5, (std::numeric_limits<double>::quiet_NaN)(), 100.0);
    primary.zoomAt(1.5, 100.0, std::numeric_limits<double>::infinity());
    primary.zoomAt((std::numeric_limits<double>::quiet_NaN)(), 100.0, 100.0);
    QCOMPARE(primary.zoom(), savedZoom);
    QCOMPARE(primary.pan(), savedPan);
    QVERIFY(std::isfinite(primary.pan().x()) && std::isfinite(primary.pan().y()));

    // Swapping view.session synchronously inside pixelChanged during pinAt()
    // must NOT pin the replacement session.
    ImageView pickerView;
    pickerView.setSize(QSizeF(320, 240));
    pickerView.setSession(sessionA.get());
    bool swapped = false;
    QObject::connect(sessionA.get(), &ImageSession::pixelChanged, &pickerView,
                     [&] {
                       if (!swapped) {
                         swapped = true;
                         pickerView.setSession(sessionB.get());
                       }
                     });
    const QRectF rectA = pickerView.imageRect();
    QVERIFY(!rectA.isEmpty());
    QVERIFY(pickerView.pinAt(rectA.center().x(), rectA.center().y()));
    QVERIFY(swapped);
    QCOMPARE(pickerView.session(), sessionB.get());
    QVERIFY(sessionA->sampleLocked());
    QVERIFY(!sessionB->sampleLocked());

    // Self-destruction inside viewChanged() emitted from itemChange(ItemSceneChange)
    // must not dereference a freed ImageView in a trailing update() call.
    struct ProbeView final : ImageView {
      void triggerSceneChange() {
        QQuickItem::ItemChangeData data(static_cast<QQuickWindow *>(nullptr));
        itemChange(QQuickItem::ItemSceneChange, data);
      }
    };
    auto probe = std::make_unique<ProbeView>();
    QPointer<ImageView> probeGuard(probe.get());
    probe->setSize(QSizeF(320, 240));
    QObject::connect(probe.get(), &ImageView::viewChanged, probe.get(), [&] {
      probe.reset();
    });
    probe->triggerSceneChange();
    QVERIFY(!probeGuard);
#endif
  }

  void imagePaneRepeatedOpenGcSoak() {
#ifdef FORMAVIEW_IMAGE_UI
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString pathA = temp.filePath("soak-a.png");
    const QString pathB = temp.filePath("soak-b.png");
    QImage imgA(64, 64, QImage::Format_RGBA8888);
    imgA.fill(QColor(30, 140, 210, 255));
    QImage imgB(48, 48, QImage::Format_RGBA8888);
    imgB.fill(QColor(210, 100, 40, 200));
    QVERIFY(imgA.save(pathA, "PNG"));
    QVERIFY(imgB.save(pathB, "PNG"));

    auto *session = qobject_cast<ImageSession *>(desktop_->image());
    QVERIFY(session);
    const QPointer<ImageSession> sessionGuard(session);
    const auto cleanup = qScopeGuard([sessionGuard] {
      if (sessionGuard)
        sessionGuard->clear();
    });
    QQmlComponent component(engine_.get());
    component.loadFromModule("FormaView.TestUI", "ImagePane");
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));

    for (int i = 0; i < 16; ++i) {
      std::unique_ptr<QObject> pane(component.createWithInitialProperties(
          {{"controller", QVariant::fromValue(desktop_.get())}}));
      QVERIFY(pane);
      auto *view = pane->findChild<ImageView *>("imageViewport");
      QVERIFY(view);
      view->setSize(QSizeF(320, 240));
      const QString &path = (i % 2 == 0) ? pathA : pathB;
      session->open(path);
      QTRY_VERIFY_WITH_TIMEOUT(session->available() && !session->busy() &&
                                   session->path() == path,
                               5000);
      const QRectF rect = view->imageRect();
      QVERIFY(!rect.isEmpty());
      const bool picked = view->pick(rect.center().x(), rect.center().y());
      if (!workflowHeadless())
        QVERIFY(picked);
      const double center = (i % 2 == 0) ? 32.0 : 24.0;
      session->sample(center, center);
      QTRY_VERIFY_WITH_TIMEOUT(session->pixel().value("valid").toBool(), 5000);
      pane.reset();
      if ((i % 4) == 3)
        session->clear();
      engine_->collectGarbage();
      QCoreApplication::processEvents();
    }
    session->clear();
    engine_->collectGarbage();
    QCoreApplication::processEvents();
    QVERIFY(!session->available());
#endif
  }

  void cleanupTestCase() {
    if (const auto mem = formaview::process_memory()) {
      evidence_["working_set_bytes"] =
          static_cast<qint64>(mem->working_set_bytes);
      evidence_["peak_working_set_bytes"] =
          static_cast<qint64>(mem->peak_working_set_bytes);
    }
    gpuSampler_.stop();
    evidence_["gpu_observed_peak_local_bytes"] = workflowHeadless() ? QJsonValue(QJsonValue::Null) : QJsonValue(peakGpuLocal_);
    evidence_["gpu_sampling"] = workflowHeadless() ? "not performed in offscreen workflow mode" :
        "DXGI per-process accounting on a retained actual QQuickWindow D3D11 "
        "adapter, "
        "250ms plus screenshots; transient peaks between samples may be "
        "missed; other enumerated adapters are not summed";
    if (auto *incubator = engine_->incubationController()) {
      QTRY_VERIFY_WITH_TIMEOUT((incubator->incubateFor(10), incubator->incubatingObjectCount() == 0), 3000);
    }
    engine_.reset();
    desktop_.reset();
    QCoreApplication::processEvents();
    QTest::qWait(100);
    if (fixtureDirectory_) {
      const auto path = fixtureDirectory_->path();
      fixtureDirectory_.reset();
      QVERIFY2(!QFileInfo::exists(path), "Generated GUI fixtures were not removed");
    }
    if (stateDirectory_) {
      const auto path = stateDirectory_->path();
      stateDirectory_.reset();
      QVERIFY2(!QFileInfo::exists(path), "GUI run state was not removed");
    }
    if (!workflowHeadless()) evidence_["gpu_after_release"] = gpuMemory();
    if (const auto mem = formaview::process_memory())
      evidence_["after_release_working_set_bytes"] =
          static_cast<qint64>(mem->working_set_bytes);
    QFile report(root_ + "/desktop-evidence.json");
    QVERIFY(report.open(QIODevice::WriteOnly));
    report.write(QJsonDocument(evidence_).toJson());
  }
};
int main(int argc, char **argv) {
  qmlRegisterType<VideoSession>("FormaView.Video", 1, 0, "VideoSession");
  QQuickStyle::setStyle("Basic");
  if (workflowHeadless() && qEnvironmentVariable("QT_QPA_PLATFORM") != "offscreen") {
    qCritical("Headless workflow tests require QT_QPA_PLATFORM=offscreen");
    return 64;
  }
  QQuickWindow::setGraphicsApi(workflowHeadless() ? QSGRendererInterface::Software : QSGRendererInterface::Direct3D11);
  QImageReader::setAllocationLimit(32);
  MeasuredApplication app(argc, argv);
  app.styleHints()->setColorScheme(Qt::ColorScheme::Dark);
  auto font = QFont{};
  font.setFamilies({"Segoe UI", "Microsoft YaHei UI"});
  font.setPixelSize(14);
  app.setFont(font);
  QCoreApplication::setOrganizationName("FormaViewTests");
  QCoreApplication::setApplicationName("Desktop");
  if (workflowHeadless()) {
    const QSet<QString> allowed{"modelAnimationCapability", "modelAnimationAvailability", "desktopQuickNavigation", "fileViewPreferenceCompatibility", "fileViewModes", "fileViewResetDuringIncubation", "iconAlignment", "quickExportWorkflow", "modelExportGuiLifecycle", "settingsDirtyLeaveCallbacks", "conversionEditorPlanBinding", "imageJobsCancelAndShutdown", "folderMenuIsolationAndPaths", "folderNavigationInteraction", "imageHistoryBeyondTwoPages", "preparedModelTreesTransferOwnership", "convertOnlyInputsAndFutureFormats", "abcGeometryCachePreview", "abcCurrentFrameExport", "filesPaneSplitterCanBeDraggedAndPersistsWidth", "imageViewSurvivesSessionDestruction", "imageViewGuardsAndReentrancy", "imagePaneRepeatedOpenGcSoak"};
    auto selected = 0;
    const auto arguments = app.arguments();
    for (auto i = 1; i < arguments.size(); ++i) {
      if (arguments[i] == "-o" && i + 1 < arguments.size()) { ++i; continue; }
      if (!allowed.contains(arguments[i])) {
        qCritical("Offscreen workflow mode accepts only explicitly selected workflow cases");
        return 64;
      }
      ++selected;
    }
    if (!selected) return 64;
  }
#ifdef FORMAVIEW_IMAGE_UI
  if (app.arguments().value(1) == "--recovery-producer") {
    if (app.arguments().size() != 5) return 20;
    const auto input = app.arguments()[2];
    const auto output = app.arguments()[3];
    ImageJobs service;
    QStringList inputs;
    for (int i = 0; i < 64; ++i) inputs.append(input + "/source.png");
    const auto wait = [](auto predicate, int timeoutMs = 35000) {
      QElapsedTimer deadline; deadline.start();
      while (!predicate() && deadline.elapsed() < timeoutMs) QTest::qWait(10);
      return predicate();
    };
    service.preflight(inputs, {{"input_roots",QStringList{input}}, {"output_roots",QStringList{output}}, {"allow_overwrite",false}}, {{"target","png"}, {"png_compression",9}}, "recovery-{index}.{ext}", "skip");
    if (!wait([&] { return !service.busy() && service.plan().value("state") == "ready"; }, reviewProducerPreflightWaitMs)) return 21;
    service.submit(true);
    if (!wait([&] { return !service.busy() && service.job().value("state") == "running"; })) return 22;
    QSaveFile ready(app.arguments()[4]);
    if (!ready.open(QIODevice::WriteOnly)) return 23;
    // Widen the publication window so the parent exercises an incomplete
    // signal deterministically if this writer ever loses atomic publication.
    QTest::qWait(150);
    const auto signalBytes = QJsonDocument(QJsonObject::fromVariantMap(service.job())).toJson();
    if (ready.write(signalBytes) != signalBytes.size() || !ready.commit()) return 24;
    return app.exec();
  }
#endif
  DesktopTests tests;
  return QTest::qExec(&tests, argc, argv);
}
#include "desktop_tests.moc"
