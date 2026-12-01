#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#endif

#include <QGuiApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QMutex>
#include <QStandardPaths>
#include <QTextStream>
#include <QWebEngineUrlScheme>
#include <QWindow>
#include <QtWebEngineQuick/QQuickWebEngineProfile>
#include <QTimer>

#include "mission/MissionFileWriter.h"
#include "mission/MissionPlanModel.h"
#include "mission/MissionPlanConverter.h"
#include "map/RasterOverlayManager.h"
#include "map/RasterOverlaySchemeHandler.h"
#include "map/TileCacheManager.h"
#include "map/TileCacheRequestInterceptor.h"
#include "map/TileCacheSchemeHandler.h"
#include "storage/AppDataPaths.h"
#include "video/VideoItem.h"
#include "vehicle/VehicleManager.h"
#include "mavlink/Mavlink.h"
#include "AppBackend.h"
#include "imagerytileprovider.h"
#include "terrainmanager.h"
#include "terraintilegeometry.h"
#include <QtWebEngineQuick/qtwebenginequickglobal.h>

namespace {

QFile *runtimeLogFile = nullptr;
QMutex runtimeLogMutex;
#ifdef _WIN32
bool stderrAvailable = false;

HANDLE outputHandle(DWORD stream)
{
    const HANDLE handle = GetStdHandle(stream);
    if (!handle || handle == INVALID_HANDLE_VALUE || GetFileType(handle) == FILE_TYPE_UNKNOWN)
        return nullptr;
    return handle;
}

bool bindOutput(FILE *stream, DWORD streamId, HANDLE handle, bool hasConsole)
{
    FILE *reopened = nullptr;
    if (!handle) {
        if (!hasConsole || freopen_s(&reopened, "CONOUT$", "w", stream) != 0)
            return false;
    } else {
        const int current = _fileno(stream);
        if (current >= 0 && _get_osfhandle(current) == reinterpret_cast<intptr_t>(handle)) {
            SetStdHandle(streamId, handle);
            return true;
        }
        // GUI entry points may leave the CRT stream without a file descriptor.
        // Initialize it first, then replace the descriptor with the inherited output.
        HANDLE copy = nullptr;
        const HANDLE process = GetCurrentProcess();
        if (!DuplicateHandle(process, handle, process, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return false;
        if (freopen_s(&reopened, "NUL", "w", stream) != 0) {
            CloseHandle(copy);
            return false;
        }
        const int descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(copy), _O_WRONLY | _O_TEXT);
        if (descriptor == -1) {
            CloseHandle(copy);
            return false;
        }
        const bool bound = _dup2(descriptor, _fileno(reopened)) == 0;
        _close(descriptor);
        if (!bound)
            return false;
    }
    SetStdHandle(streamId, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(reopened))));
    setvbuf(reopened, nullptr, _IONBF, 0);
    return true;
}

void bindTerminalOutput()
{
    const HANDLE inheritedOut = outputHandle(STD_OUTPUT_HANDLE);
    const HANDLE inheritedErr = outputHandle(STD_ERROR_HANDLE);
    // Attach can only join an existing console. Explorer launches can proceed
    // without one, while explicit redirection works even without a console.
    const bool hasConsole = GetConsoleCP() != 0 || AttachConsole(ATTACH_PARENT_PROCESS);
    bindOutput(stdout, STD_OUTPUT_HANDLE, inheritedOut, hasConsole);
    stderrAvailable = bindOutput(stderr, STD_ERROR_HANDLE, inheritedErr, hasConsole);
}
#else
constexpr bool stderrAvailable = true;
#endif

void runtimeMessageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    const char *level = "INFO";
    switch (type) {
    case QtDebugMsg:
        level = "DEBUG";
        break;
    case QtInfoMsg:
        level = "INFO";
        break;
    case QtWarningMsg:
        level = "WARN";
        break;
    case QtCriticalMsg:
        level = "CRITICAL";
        break;
    case QtFatalMsg:
        level = "FATAL";
        break;
    }

    const QString line = QStringLiteral("%1 [%2] %3 (%4:%5)\n")
            .arg(QDateTime::currentDateTime().toString(Qt::ISODateWithMs),
                 QString::fromLatin1(level),
                 message,
                 QString::fromLatin1(context.file ? context.file : "unknown"))
            .arg(context.line);

    {
        QMutexLocker locker(&runtimeLogMutex);
        if (runtimeLogFile && runtimeLogFile->isOpen()) {
            runtimeLogFile->write(line.toUtf8());
            runtimeLogFile->flush();
        }
    }

    if (stderrAvailable) {
        const QByteArray output = line.toUtf8();
        fwrite(output.constData(), 1, size_t(output.size()), stderr);
        fflush(stderr);
    }

    if (type == QtFatalMsg) {
        abort();
    }
}

void installRuntimeLogger()
{
    const QString logRoot = AppDataPaths::logsDirectory();
    AppDataPaths::ensureDirectory(logRoot);

    runtimeLogFile = new QFile(logRoot + QStringLiteral("/runtime.log"));
    if (runtimeLogFile->open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        runtimeLogFile->write("\n--- BonV GCS session start ---\n");
        runtimeLogFile->flush();
    } else {
        delete runtimeLogFile;
        runtimeLogFile = nullptr;
    }
    if (runtimeLogFile || stderrAvailable)
        qInstallMessageHandler(runtimeMessageHandler);
}

} // namespace

int main(int argc, char *argv[])
{
#ifdef _WIN32
    bindTerminalOutput();
#endif
    qputenv("QT_QUICK_CONTROLS_STYLE", "Basic");

    QWebEngineUrlScheme qrcScheme(QByteArrayLiteral("qrc"));
    qrcScheme.setFlags(
        QWebEngineUrlScheme::SecureScheme
        | QWebEngineUrlScheme::LocalAccessAllowed
        | QWebEngineUrlScheme::CorsEnabled
        | QWebEngineUrlScheme::ViewSourceAllowed);

    QWebEngineUrlScheme::registerScheme(qrcScheme);

    QWebEngineUrlScheme bonvScheme(QByteArrayLiteral("bonv"));
    bonvScheme.setSyntax(QWebEngineUrlScheme::Syntax::Host);
    bonvScheme.setFlags(QWebEngineUrlScheme::SecureScheme
        | QWebEngineUrlScheme::CorsEnabled
        | QWebEngineUrlScheme::FetchApiAllowed);
    QWebEngineUrlScheme::registerScheme(bonvScheme);

    QtWebEngineQuick::initialize();
    QCoreApplication::setOrganizationName(QStringLiteral("BonV"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("bonv.local"));
    QCoreApplication::setApplicationName(QStringLiteral("BonV GCS"));

    QGuiApplication app(argc, argv);

    app.setWindowIcon(QIcon(QStringLiteral(":/logo/BonVGCS_Icon.png")));
    AppDataPaths::ensureAllDirectories();
    installRuntimeLogger();
    qDebug() << "========== BonV GCS Starting ==========";
    qDebug() << "Qt Version:" << QT_VERSION_STR;
    qDebug() << "Current directory:" << QDir::currentPath();

    TileCacheManager tileCacheManager;
    auto *webProfile = QQuickWebEngineProfile::defaultProfile();
    webProfile->installUrlSchemeHandler(
        QByteArrayLiteral("bonv"),
        new TileCacheSchemeHandler(&tileCacheManager, webProfile));
    webProfile->setUrlRequestInterceptor(new TileCacheRequestInterceptor(webProfile));

    VehicleManager manager;
    MissionFileWriter missionFileWriter;
    MissionPlanModel missionPlanModel;
    MissionPlanConverter missionPlanConverter;
    if (auto *activeVehicle = qobject_cast<Vehicle *>(manager.activeVehicle())) {
        if (auto *mavlink = qobject_cast<Mavlink *>(activeVehicle->mavlink()))
            mavlink->setMissionPlanModel(&missionPlanModel);
    }
    RasterOverlayManager rasterOverlayManager;
    AppBackend appBackend;

    // Destroy the QML views before the objects exposed through their context.
    QQmlApplicationEngine engine;

    qmlRegisterUncreatableType<Vehicle>("Vehicle", 1, 0, "Vehicle", "Not creatable");
    qmlRegisterType<VideoItem>("BonV.Video", 1, 0, "VideoItem");
    qmlRegisterType<ImageryTileProvider>("DroneTerrainSim", 1, 0, "ImageryTileProvider");
    qmlRegisterType<TerrainManager>("DroneTerrainSim", 1, 0, "TerrainManager");
    qmlRegisterType<TerrainTileGeometry>("DroneTerrainSim", 1, 0, "TerrainTileGeometry");
    engine.rootContext()->setContextProperty("vehicleManager", &manager);
    engine.rootContext()->setContextProperty("missionFileWriter", &missionFileWriter);
    // MP-2 deliberately exposes the editable plan without synchronizing it to
    // legacy transfer or display representations.  MP-3 owns that boundary.
    engine.rootContext()->setContextProperty("missionPlanModel", &missionPlanModel);
    engine.rootContext()->setContextProperty("missionPlanConverter", &missionPlanConverter);
    engine.rootContext()->setContextProperty("rasterOverlayManager", &rasterOverlayManager);
    engine.rootContext()->setContextProperty("tileCacheManager", &tileCacheManager);
    engine.rootContext()->setContextProperty("backend", &appBackend);

    const QUrl url(QStringLiteral("qrc:/qml/core/App.qml"));

    engine.load(url);
    QObject *root = engine.rootObjects().isEmpty() ? nullptr : engine.rootObjects().first();

    if (root) {

        QObject::connect(root, &QObject::destroyed, []() {
            qDebug() << "***** ROOT WINDOW DESTROYED *****";
        });

        if (QWindow *window = qobject_cast<QWindow *>(root)) {

            QObject::connect(window, &QWindow::visibleChanged, [window]() {
                qDebug() << "VISIBLE =" << window->isVisible();
            });

            QObject::connect(window, &QWindow::visibilityChanged,
                            [](QWindow::Visibility v) {
                qDebug() << "VISIBILITY =" << v;
            });

            QObject::connect(window, &QWindow::activeChanged,
                            [window]() {
                qDebug() << "ACTIVE =" << window->isActive();
            });

            QObject::connect(window, &QObject::destroyed, []() {
                qDebug() << "WINDOW DESTROYED";
            });
        }
    }

    if (engine.rootObjects().isEmpty()) {
        return -1;
    }

    const QIcon appIcon(QStringLiteral(":/logo/BonVGCS_Icon.png"));
    for (QObject *rootObject : engine.rootObjects()) {
        if (QWindow *window = qobject_cast<QWindow *>(rootObject)) {
            window->setIcon(appIcon);
        }
    }

    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, []() {
        qDebug() << "GUI thread alive";
    });
    timer.start(1000);

    return app.exec();
}
