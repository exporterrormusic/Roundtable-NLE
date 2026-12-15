// ROUNDTABLE NLE — entry point

#include <QApplication>
#include "AppPaths.h"
#include "Settings.h"
#include <QTemporaryDir>
#ifdef _WIN32
#include "ui/workspace/Editor.h"
#endif
#include "PathUtils.h"
#include <QGuiApplication>
#include <QScreen>
#include <QDir>
#include <QFileInfo>
#include <QIcon>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QStyleFactory>
#include <QTimer>
#include <QAbstractNativeEventFilter>

#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif

#include "ui/App.h"
#include "ui/MainWindow.h"
#include "ui/SplashScreen.h"
#include "ui/UiScale.h"
#include "ui/NoElideTabStyle.h"
#include "ui/widgets/PressFeedback.h"
#include "ui/widgets/SpinBoxScrubber.h"
#include "ui/QtHelpers.h"
#include "CrashHandler.h"
#include "EnvVar.h"
#include "HangWatchdog.h"

// FFmpeg log suppression
#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libavutil/log.h>
}
#endif

#ifdef _WIN32
// Refuse Windows UI-Automation / MSAA object requests (WM_GETOBJECT) so Qt's
// accessibility bridge is NEVER built or reactivated.  That bridge crashes
// querying a torn-down widget's windowHandle — a recurring ACCESS_VIOLATION
// entirely inside Qt6Widgets / UIAutomationCore (crash_log 2026-06-06 and
// 2026-06-19).  QT_ACCESSIBILITY=0 alone doesn't hold because an external UIA
// client (an injected overlay like Overwolf / NVIDIA, or a screen reader)
// reactivates it at runtime.  Declining the request stops it at the source.
// We don't ship screen-reader support, so this is safe.
class UiaBlockFilter : public QAbstractNativeEventFilter
{
public:
    bool nativeEventFilter(const QByteArray& type, void* message, qintptr* result) override
    {
        if (type == "windows_generic_MSG" && message) {
            auto* msg = static_cast<MSG*>(message);
            if (msg->message == WM_GETOBJECT) {
                if (result) *result = 0;   // "no accessibility object for this window"
                return true;               // handled — Qt never responds / builds a11y
            }
        }
        return false;
    }
};
#endif

// ── Event loop runner (simple wrapper for consistency)
static int runEventLoop(QApplication& app) { return app.exec(); }

int main(int argc, char* argv[])
{
    // Per-Monitor DPI v2 (must be set before ANY window is created)
#ifdef _WIN32
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif

    // High DPI scaling
    QApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);

    // Suppress harmless Qt warnings
    rt::installQtMessageFilter();

    // Enable debug heap: tracks allocations for leak detection at exit.
    // Full CHECK_ALWAYS_DF is too slow for startup (10-50x) — we skip it
    // here and rely on Windows' heap FailFast for corruption detection.
#ifdef _DEBUG
#include <crtdbg.h>
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_LEAK_CHECK_DF);
#endif

    // ── Application root ──────────────────────────────────────────────
    // assets/ and logs/ live under one root: the repo root in dev builds,
    // the install folder otherwise (see AppPaths.h).  Make it the working
    // directory so the relative "assets/..." paths stored in projects and
    // presets resolve the same however the app was launched.
    // NEVER put logs in %LOCALAPPDATA% — they must be easy to find.
#if defined(_WIN32) && defined(ROUNDTABLE_PORTABLE_EDITOR)
    _wputenv_s(L"ROUNDTABLE_ROOT", L"");
#endif
    const bool rootIsCurrent = rt::AppPaths::makeRootCurrentDirectory();
    const std::filesystem::path logRoot = rt::AppPaths::root() / "logs";
    std::filesystem::create_directories(logRoot);

    // Crash handler — install with unified log root as crash directory
    rt::CrashHandler::install(logRoot);
    spdlog::info("Crash logs → {}", rt::pathToUtf8(logRoot));
    spdlog::info("Application root → {}{}", rt::pathToUtf8(rt::AppPaths::root()),
                 rootIsCurrent ? "" : " (could not make it the working directory)");

    // Deduplicate the crash log from previous sessions so it doesn't
    // balloon during crash loops (e.g., paint recursion or TDR storms).
    rt::CrashHandler::deduplicateCrashLog();

    // Logging: console + perf_log.txt (in unified log root)
    {
        auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        std::shared_ptr<spdlog::sinks::basic_file_sink_mt> file_sink;
        try {
            auto logPath = logRoot / "perf_log.txt";
            file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(
                rt::pathToUtf8(logPath), /*truncate=*/true);
        } catch (const std::exception& e) {
            spdlog::warn("Could not create file logger: {}", e.what());
        }
        auto logger = std::make_shared<spdlog::logger>("multi",
            file_sink
                ? spdlog::sinks_init_list{console_sink, file_sink}
                : spdlog::sinks_init_list{console_sink});

        // Release builds default to `warn` so the 891+ spdlog::info calls
        // on the happy path don't flood perf_log.txt / the console.
        // Override with ROUNDTABLE_LOG_LEVEL=trace|debug|info|warn|err|off
        // for support-channel bug reports.
        auto logLevel = spdlog::level::warn;
        if (const auto env = rt::envVar("ROUNDTABLE_LOG_LEVEL")) {
            auto parsed = spdlog::level::from_str(*env);
            if (parsed != spdlog::level::off || *env == "off")
                logLevel = parsed;
        }
        logger->set_level(logLevel);
        logger->set_pattern("[%H:%M:%S.%e] [%^%l%$] %v");
        logger->flush_on(spdlog::level::warn);
        spdlog::set_default_logger(logger);
        spdlog::flush_every(std::chrono::seconds(1));
    }
    spdlog::info("ROUNDTABLE NLE v{} starting", ROUNDTABLE_VERSION);

    // Windows timer resolution (1ms for accurate QTimer)
#ifdef _WIN32
    timeBeginPeriod(1);

    // Prevent OBS graphics hook from injecting into Roundtable's Vulkan
    // swapchain.  OBS's ow-graphics-hook64.dll can cause ACCESS_VIOLATION
    // when it tries to hook Vulkan present calls during playback, as seen
    // in crash logs (CODE=0xC0000005 at ow-graphics-hook64.dll+0x89b1).
    // This env var tells the OBS hook DLL to skip this process entirely.
    // Also set DISABLE_OGL_HOOK as a belt-and-suspenders measure — some
    // OBS versions check both names.
    ::SetEnvironmentVariableW(L"DISABLE_VULKAN_HOOK", L"1");
    ::SetEnvironmentVariableW(L"DISABLE_OGL_HOOK", L"1");
#endif

    // Disable Qt's accessibility (UI Automation) bridge.  When a Windows UI
    // Automation client is active (Narrator, Voice Access, some IME/recording
    // tools), a focus change drives QAccessible::updateAccessibility ->
    // UIAutomationCore.dll -> QAccessibleWidget::window -> QWidget::windowHandle
    // on a widget that may already be torn down, causing an ACCESS_VIOLATION
    // entirely inside Qt's a11y bridge (see crash_log.txt 2026-06-06 18:38:20).
    // We don't ship screen-reader support, so disable the bridge outright.
    // Must be set before QApplication is constructed.
    qputenv("QT_ACCESSIBILITY", "0");

    // Silence FFmpeg logging
#ifdef ROUNDTABLE_HAS_FFMPEG
    av_log_set_level(AV_LOG_QUIET);
#endif

    // Qt Application
    QApplication qtApp(argc, argv);
#ifdef _WIN32
    // Block the a11y bridge at the source (see UiaBlockFilter) — the env var
    // above isn't enough once an external UIA client reactivates it.
    static UiaBlockFilter s_uiaBlocker;
    qtApp.installNativeEventFilter(&s_uiaBlocker);
#endif
    qtApp.setStyle(new NoElideTabStyle(qtApp.style()->objectName()));
    // App-wide interaction feel: drag-to-scrub on every numeric field and a
    // visible pressed state on buttons whose local QSS lacks one.
    rt::SpinBoxScrubber::install(&qtApp);
    rt::PressFeedback::install(&qtApp);
    qtApp.setApplicationName("ROUNDTABLE NLE");
    qtApp.setApplicationVersion(ROUNDTABLE_VERSION);
    qtApp.setOrganizationName("Roundtable");

    const bool checking = qtApp.arguments().contains("--capture-workspace");
#ifdef _WIN32
    // Keep ordinary installs on their existing settings and project paths.
    // Captures always have a disposable profile, even in the regular editor.
    QTemporaryDir scratch;
    if (!scratch.isValid()) return 11;
    const auto home = rt::findProjectRoot();
#ifdef ROUNDTABLE_PORTABLE_EDITOR
    const bool portable = true;
    if (QDir(home) != QDir(QCoreApplication::applicationDirPath()) ||
        QDir(home) != QDir(QString::fromStdWString(rt::AppPaths::root().wstring()))) return 10;
#else
    const bool portable = false;
#endif
    if (checking || portable) {
        const auto state = checking ? scratch.path() : home;
        QSettings::setDefaultFormat(QSettings::IniFormat);
        for (auto scope : {QSettings::UserScope, QSettings::SystemScope})
            QSettings::setPath(QSettings::IniFormat, scope, state + "/settings");
        if (!QDir().mkpath(state + "/projects")) return 12;
        auto settings = rt::appSettings();
        if (!settings.contains("ProjectsDirectory"))
            settings.setValue("ProjectsDirectory", checking ? state + "/projects" : "projects");
        studio2::installOriginalLayouts(settings);
        if (!checking) studio2::discoverLocalRuntimes(settings, home);
        settings.sync();
        if (settings.status() != QSettings::NoError) return 13;
    } else {
        auto settings = rt::appSettings();
        studio2::discoverLocalRuntimes(settings, home);
    }
#endif

    // Initialise global UI scale from primary screen
    if (auto* primary = QGuiApplication::primaryScreen()) {
        const double primaryLogical  = primary->logicalDotsPerInch();
        const double primaryPhysical = primary->physicalDotsPerInch();
        const double primaryDpr      = primary->devicePixelRatio();
        double baseline = 96.0;
        baseline = std::max(baseline, primaryLogical);
        baseline = std::max(baseline, primaryPhysical);
        baseline = std::max(baseline, 96.0 * primaryDpr);
        rt::UiScale::setBaselineDpi(baseline);
        rt::UiScale::updateForScreen(primary);
        spdlog::info("UiScale: baseline={:.0f} factor={:.2f} (primary logicalDpi={:.0f} physDpi={:.0f} dpr={:.2f})",
                     baseline, rt::UiScale::factor(),
                     primaryLogical, primaryPhysical, primaryDpr);
    }

#ifdef _WIN32
    // AppUserModelID for taskbar icon stability
    {
        using SetAppIdFn = HRESULT (WINAPI*)(PCWSTR);
        HMODULE shell32 = LoadLibraryW(L"shell32.dll");
        if (shell32) {
            auto setAppId = reinterpret_cast<SetAppIdFn>(
                GetProcAddress(shell32, "SetCurrentProcessExplicitAppUserModelID"));
            if (setAppId)
                setAppId(L"Roundtable.NLE");
            FreeLibrary(shell32);
        }
    }
#endif

    // Set CWD to project root (PORTABILITY)
    QString projectRoot = rt::findProjectRoot();
    QDir::setCurrent(projectRoot);
    std::filesystem::current_path(projectRoot.toStdString());
    spdlog::info("Project root: {}", projectRoot.toStdString());

    // Application icon
    QIcon appIcon;
    {
        QString icoPath = QDir(projectRoot).filePath("build/icon.ico");
        QString pngPath = QDir(projectRoot).filePath("icon.png");
        if (QFileInfo::exists(icoPath))
            appIcon = QIcon(icoPath);
        else if (QFileInfo::exists(pngPath))
            appIcon = QIcon(pngPath);
        if (!appIcon.isNull())
            qtApp.setWindowIcon(appIcon);
    }

    // Register .rtp file association (Windows, per-user)
#ifdef _WIN32
    if (!checking && !portable) {
        QString exePath = QCoreApplication::applicationFilePath();
        exePath.replace('/', '\\');

        auto setReg = [](const QString& key, const QString& value) {
            HKEY hKey;
            std::wstring wKey = key.toStdWString();
            std::wstring wVal = value.toStdWString();
            if (RegCreateKeyExW(HKEY_CURRENT_USER, wKey.c_str(), 0, nullptr,
                                0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
                RegSetValueExW(hKey, nullptr, 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(wVal.c_str()),
                               static_cast<DWORD>((wVal.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(hKey);
            }
        };

        setReg("Software\\Classes\\.rtp", "Roundtable.Project");
        setReg("Software\\Classes\\Roundtable.Project", "Roundtable Project File");
        setReg("Software\\Classes\\Roundtable.Project\\DefaultIcon",
               "\"" + exePath + "\",0");
        setReg("Software\\Classes\\Roundtable.Project\\shell\\open\\command",
               "\"" + exePath + "\" \"%1\"");

        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
#endif

    // ── Splash screen ────────────────────────────────────────────────────
    rt::SplashScreen splash(
        QDir(projectRoot).filePath("icon.png"), ROUNDTABLE_VERSION);
    if (!checking) splash.show();
    else splash.setAttribute(Qt::WA_DontShowOnScreen);
    splash.setStatus("Initializing...");
    splash.setProgress(5);

    // App services
    rt::App app;

    splash.setStatus("Loading subsystems...");
    splash.setProgress(15);
    if (!app.init())
    {
        spdlog::critical("Failed to initialize application services");
        splash.hide();
        if (!checking) QMessageBox::critical(
            nullptr,
            QStringLiteral("GPU Initialization Failed"),
            QStringLiteral(
                "ROUNDTABLE could not initialize its Vulkan renderer and cannot start.\n\n"
                "A Vulkan 1.3-capable GPU and current graphics driver are required. "
                "Update or reinstall the graphics driver, then try again.\n\n"
                "Details were written to the application log."));
        return 1;
    }
    splash.setProgress(60);

    splash.setStatus("Building interface...");
    if (!app.createMainWindow())
    {
        spdlog::critical("Failed to create main window");
        return 1;
    }
#ifdef _WIN32
    if (!studio2::mount(*app.mainWindow(), scratch.path(), checking)) {
        spdlog::critical("Workspace initialization failed");
        return 14;
    }
    spdlog::info("Roundtable workspace ready. Profile={} root={}",
                 checking ? "capture" : portable ? "portable" : "standard", home.toStdString());
#endif
    splash.setProgress(90);

    // Enforce icon on main window
    if (auto* mw = app.mainWindow()) {
        if (!appIcon.isNull())
            mw->setWindowIcon(appIcon);
#ifdef _WIN32
        HWND hwnd = reinterpret_cast<HWND>(mw->winId());
        HICON hSmall = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr),
            MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
        HICON hBig = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr),
            MAKEINTRESOURCEW(1), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
        if (hSmall)
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hSmall));
        if (hBig)
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hBig));
#endif
    }

    // ── Handle --capture-workspace (continued from createMainWindow) ────
    // If we captured the workspace, skip the splash fade and timers —
    // the app will quit as soon as the event loop starts.
    if (checking) {
        QTimer::singleShot(0, &qtApp, &QCoreApplication::quit);
        return runEventLoop(qtApp);
    }

    splash.setStatus("Ready");
    splash.setProgress(100);

    // Fade out splash and raise main window
    splash.finish(app.mainWindow());

    // Check for auto-save recovery (after splash is fully dismissed so the
    // modal QMessageBox it shows won't be blocked by a lingering splash).
    QTimer::singleShot(0, app.mainWindow(), &rt::MainWindow::checkCrashRecovery);

    // Check for updates (deferred to avoid slowing startup)
#ifndef ROUNDTABLE_PORTABLE_EDITOR
    QTimer::singleShot(3000, app.mainWindow(), &rt::MainWindow::onCheckForUpdatesSilent);
#endif

    // UI hang watchdog: a stalled event loop gets its stack logged to
    // crash_log.txt.  Armed by the first heartbeat, i.e. once the event loop
    // runs, so the blocking startup above never reads as a hang.
    rt::HangWatchdog::start();
    QTimer hangHeartbeat;
    QObject::connect(&hangHeartbeat, &QTimer::timeout,
                     [] { rt::HangWatchdog::heartbeat(); });
    hangHeartbeat.start(250);

    spdlog::info("ROUNDTABLE NLE ready — entering event loop");

    int result = runEventLoop(qtApp);

    spdlog::info("ROUNDTABLE NLE shutdown complete");
    return result;
}
