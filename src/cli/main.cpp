#include "theme.h"
#include "sessions.h"
#include "shelf.h"
#include "main.h"
#include <iostream>
#include "cli/climodes.h"
#include "cli/cliapp.h"      // the CLI app: `VidyaGod <group> <command>`
#include "commandserver.h"   // the running app's command socket
#include <QLocalSocket>
#include "apppaths.h"
#include "platform/platform.h"
#include "commonutils.h"
#include "manifestmodel.h"
#include "packagecatalog.h"
#include "vgdelta.h"       // .vgdelta generate + verify (shared with vidyagodfs) — the --convert-delta-chain tool
#include "prelaunchwindow.h"
#include "deckshell.h"       // ControllerMode::StartsInController — controller mode or the desktop window at start
#include "gamepicker.h"
#include "containerwrapper.h"
#include "quitsignals.h"     // a quit signal ends game sessions properly first
#include "ipfswrapper.h"
#include "vgipfsapi.h"     // VgSetLogVerbose — the --log flag flips the Go node's verbose trace
#include <cstdio>          // std::setvbuf for --log stderr (redirect itself is open+dup2)
#include <cstdlib>         // ::setenv / _putenv_s
#ifdef __GLIBC__
#include <malloc.h>          // mallopt: the CLI's fixed mmap threshold
#endif
#include <fcntl.h>         // --log: open flags (portable header; O_* on POSIX, _O_* on Windows)
#ifdef _WIN32
#include <io.h>            // --log: _open/_dup2/_close
#include <sys/stat.h>      //   … _S_IREAD/_S_IWRITE
#endif
#include "sandboxlayer.h"
#include "a11ynames.h"   // auto-name every control for AT-SPI + findChild

#include <QComboBox>
#include <QAbstractScrollArea>
#include <QWheelEvent>

#include <algorithm>
#include <chrono>
#include <thread>
#include <fstream>           // portable positioned reads (convert-delta-chain byte-verify)
#ifdef __linux__
#include <unistd.h>          // the overlay-sandbox ping test (Linux/bwrap-only) forks + execvp's + waitpid's
#ifndef _WIN32
#include <fcntl.h>           // --convert-delta-chain maps the archives (open/O_RDONLY)
#include <sys/mman.h>        //   … mmap/madvise: keep multi-GB inputs in evictable page cache, not anon RAM
#include <sys/stat.h>        //   … fstat for the mapped length
#endif
#include <sys/wait.h>
#endif

// Single-instance guard now lives behind the Platform shim (Platform::AcquireSingleInstanceLock):
// POSIX flock on a lock file on Linux, a session-named mutex on Windows. See platform.h.

//Application-wide event filter that stops a QComboBox from changing its value when the mouse
//wheel is scrolled over it (a very easy way to accidentally mutate settings). Qt's
//QComboBox::wheelEvent cycles the selection on hover-scroll regardless of focus, so the wheel is
//blocked on the (closed) combo control unconditionally — the value is still changed by clicking or
//by arrow keys. The open dropdown LIST is a separate widget, so scrolling an actually-open list
//still works. To keep scrollable pages usable, the swallowed wheel is redirected to the nearest
//enclosing scroll area so the page still scrolls past the combo. Installed once on the
//QApplication, so it covers every combo, including ones created dynamically.
class WheelGuard : public QObject
{
public:
    using QObject::QObject;
protected:
    bool eventFilter(QObject * Obj, QEvent * Event) override
    {
        if (Event->type() == QEvent::Wheel)
            if (QComboBox * Combo = qobject_cast<QComboBox *>(Obj))
            {
                //Forward the scroll to the surrounding scroll area (if any) instead of the combo.
                for (QWidget * W = Combo->parentWidget(); W; W = W->parentWidget())
                    if (QAbstractScrollArea * SA = qobject_cast<QAbstractScrollArea *>(W))
                    {
                        QCoreApplication::sendEvent(SA->viewport(), Event);
                        break;
                    }
                return true; //never let the hovered combo consume the wheel
            }
        return QObject::eventFilter(Obj, Event);
    }
};


#include <QSurfaceFormat>

//Data dir: normally ~/.VidyaGod, but PORTABLE mode keeps everything beside the app so the whole thing travels on a USB
//stick. The "app location" the user sees is the AppImage file ($APPIMAGE) when running as one, else the binary's own
//directory. Portable is enabled by placing either a "portable" marker file or a "VidyaGod_data" directory next to the
//app. --data-dir (Override) wins over both (testing: a second instance with its own repo + lock beside the main one).
static QString ResolveDataPath(const std::string &Override, bool *Portable)
{
    *Portable = false;
    if (!Override.empty()) return QString::fromStdString(Override);
    std::filesystem::path AppLocation;
    if (const char *AppImagePath = ::getenv("APPIMAGE"))
        AppLocation = std::filesystem::path(AppImagePath).parent_path();
    else
    {
        std::filesystem::path Self = Platform::SelfExe();
        if (!Self.empty()) AppLocation = Self.parent_path();
    }
    if (!AppLocation.empty())
    {
        std::error_code Ec;
        std::filesystem::path PortableData = AppLocation / "VidyaGod_data";
        if (std::filesystem::exists(AppLocation / "portable", Ec) ||
            std::filesystem::exists(AppLocation / "portable.txt", Ec) ||
            std::filesystem::is_directory(PortableData, Ec))
        {
            *Portable = true;
            return QString::fromStdString(PortableData.string());
        }
    }
    return QDir::homePath() + "/.VidyaGod";
}

int main(int argc, char *argv[])
{
    // The package editor hosts Dear ImGui in a QOpenGLWidget; ImGui's shaders need GL 3.2+, and Qt's default
    // surface format is 2.0 — which compiles nothing and renders a blank canvas. Request 3.3 core app-wide,
    // before any widget exists.
    QSurfaceFormat GlFmt;
    GlFmt.setRenderableType(QSurfaceFormat::OpenGL);
    GlFmt.setVersion(3, 3);
    GlFmt.setProfile(QSurfaceFormat::CoreProfile);
    QSurfaceFormat::setDefaultFormat(GlFmt);

    //IN-SANDBOX INIT: when invoked as `VidyaGod --sandbox-init …` (bwrap's payload inside a nested sandbox), do the
    //low-level setup (mount vidyagodfs, bring up the overlay TUN + hand its fd to the parent) and execvp the game.
    //Must be the FIRST thing in main() — before the single-instance lock, config init, or any Qt — because this is
    //PID ~1 of a throwaway namespace, not a normal VidyaGod run.
    if (SandboxLayer::IsSandboxInit(argc, argv))
        return SandboxLayer::RunSandboxInit(argc, argv);

    //THE CLI APP: `VidyaGod <group> <command> …`, `VidyaGod help` — everything the program does and shows, by name
    //(cliapp.h). It runs the command inside the app when one is up on the data dir (its command socket), else here.
    if (CliApp::Wants(argc, argv))
    {
#ifdef __GLIBC__
        //A fixed mmap threshold, as the mount's (VidyaGodFS main.cpp): glibc raises its threshold to the size of the first
        //large block freed, and from then on every decompressed delta block (256 KiB) and read buffer (4 MiB) of a tree
        //make or a coded container's read went into a thread's heap, which kept its holes: Subnautica's tree make held
        //3.1 GB of thread heaps (~150 of 64 MiB) beside 1 GB of main heap, verifying its tree in the converter's 8 GB
        //scope (12-02), and was killed there.
        mallopt(M_MMAP_THRESHOLD, 128 * 1024);
#endif
        CliApp::Hooks H;
        H.DataDir = [](const std::string &Override) {
            bool Portable = false;
            const QString P = ResolveDataPath(Override, &Portable);
            AppPaths::SetDataRoot(QDir(P).absolutePath().toStdString());
            AppPaths::SetMode(!Override.empty() ? AppPaths::Mode::CliPaths
                              : Portable        ? AppPaths::Mode::Portable
                                                : AppPaths::Mode::Normal);
            return P;
        };
        H.InitConfig = &InitializeGlobalConfigJSON;
        return CliApp::Main(argc, argv, H);
    }

    //Parse command line arguments and initialize RuntimeParameters struct.
    //Must happen before QApplication so headless runs never touch the display.
    LaunchParameters LaunchParameters = ParseCommandLineArguments(argc, argv);
    //--variant names a row OF a tile: without --tile (or a --node to launch) it has nothing to select, and the GUI
    //starting instead read as a launch that silently did nothing.
    if (!LaunchParameters.LaunchVariant.empty() && LaunchParameters.LaunchTile.empty() && LaunchParameters.LaunchNodeId.empty())
    {
        std::cerr << "--variant '" << LaunchParameters.LaunchVariant << "' needs --tile <UID> (or --node <id>) to choose from\n";
        return 2;
    }

    //--log <file>: capture the ENTIRE run for a field-debug session. freopen reuses fd 2, so BOTH the C++ side
    //(std::cerr) and the embedded Go node (os.Stderr) land in one file; unbuffered so the last lines survive a
    //hard crash. VG_VERBOSE turns on the C++ OUT-chatter (read once, so set it before any VerboseLogging() call),
    //and VgSetLogVerbose flips the Go node's vlog trace (it reads an atomic, so it works even though the .so's
    //package init already ran). Done here — the earliest point after arg parsing — so nothing is missed.
    if (!LaunchParameters.LogFilePath.empty())
    {
        //open+dup2, NOT freopen: freopen CLOSES the stream before attempting the open, so a bad path (typo'd
        //--log target — the flag exists for ad-hoc field debugging) would free fd 2, the next opened file would
        //inherit it, and every stderr write from then on would corrupt that file. dup2 either succeeds atomically
        //or leaves fd 2 exactly as it was. Windows spellings via the #ifdef (adversarial round-3: the POSIX names
        //don't compile under MinGW and would have broken the Windows port silently while its CI job is red).
#ifdef _WIN32
        const int LogFd = ::_open(LaunchParameters.LogFilePath.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC, _S_IREAD | _S_IWRITE);
        const bool Redirected = LogFd >= 0 && ::_dup2(LogFd, 2) == 0;
#else
        const int LogFd = ::open(LaunchParameters.LogFilePath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const bool Redirected = LogFd >= 0 && ::dup2(LogFd, 2) == 2;
#endif
        if (Redirected)
        {
            //If stderr started CLOSED (daemonized launch), open() itself returned fd 2 — closing it would free
            //the stderr we just installed and re-arm the exact bug this replaced (adversarial round-2).
#ifdef _WIN32
            if (LogFd != 2) ::_close(LogFd);
            ::_putenv_s("VG_VERBOSE", "1");
#else
            if (LogFd != 2) ::close(LogFd);
            ::setenv("VG_VERBOSE", "1", 1);
#endif
            std::setvbuf(stderr, nullptr, _IONBF, 0);   // crash-safe: every line hits disk immediately
            VgSetLogVerbose(1);
            LogOut("main.cpp", "Verbose logging → " + LaunchParameters.LogFilePath + " (this run)");
        }
        else
        {
#ifdef _WIN32
            if (LogFd >= 0) ::_close(LogFd);
#else
            if (LogFd >= 0) ::close(LogFd);
#endif
            LogErr("main.cpp", "--log: cannot open " + LaunchParameters.LogFilePath + " — continuing without file logging");
        }
    }

    LogOut("main.cpp", "Running VidyaGod in " + LaunchParameters.CurrentPath.string());
    LogOut("main.cpp", "Headless PackagePath: " + LaunchParameters.HeadlessPackagePath.string());

    //Auto-detect package-directory mode: if no --package flag was passed, check whether
    //the current working directory itself is a package. This lets users simply cd into a
    //package and run the binary directly without any extra flags.
    if (!LaunchParameters.HasHeadlessPackagePath && LaunchParameters.DataDir.empty())
    {
        //If the working directory is itself a package bundle (has node files), run it self-contained: a single
        //PreLaunchWindow (no library, no IPFS), with ALL paths inside the package dir — equivalent to
        //  --data-dir DIR --package-dir DIR --runtime-dir DIR --userdata-dir DIR.
        //It is a GUI dialog (not headless) — even one game has runner/variant/module configs to choose.
        LogOut("main.cpp", "Checking if running in a PACKAGEDIR.");
        if (IsRunningInPackageDir(LaunchParameters.CurrentPath))
        {
            const std::string Dir = LaunchParameters.CurrentPath.string();
            LaunchParameters.HasHeadlessPackagePath = true;
            LaunchParameters.RunningInPackageDir = true;
            LaunchParameters.HeadlessPackagePath = LaunchParameters.CurrentPath;
            LaunchParameters.DataDir             = Dir;   // AppDataPath = package dir
            LaunchParameters.PackageDirOverride  = Dir;
            LaunchParameters.RuntimeDirOverride  = Dir;
            LaunchParameters.UserDataDirOverride = Dir;
        }
    }

    bool Portable = false;
    const QString AppDataPath = ResolveDataPath(LaunchParameters.DataDir, &Portable);

    //Find and create AppDataDir. mkpath is a no-op if it already exists.
    QDir AppDataDir(AppDataPath);
    AppDataDir.mkpath(".");
    //Publish the resolved root as the single source of truth for every VidyaGod-produced path (launch TEMP, the
    //LIBRARY default, …) so portable / --data-dir relocate the WHOLE footprint — not just the ipfs repo + lock.
    AppPaths::SetDataRoot(AppDataDir.absolutePath().toStdString());
    //Record the run mode — it gates daemon/tray + start-on-login (see AppPaths::Mode). In-package wins (run + exit,
    //no daemon); then explicit CLI paths; then portable; else normal.
    AppPaths::SetMode(LaunchParameters.RunningInPackageDir ? AppPaths::Mode::InPackage
                      : !LaunchParameters.DataDir.empty()  ? AppPaths::Mode::CliPaths
                      : Portable                           ? AppPaths::Mode::Portable
                                                           : AppPaths::Mode::Normal);
    //Per-launch path overrides (--package-dir / --runtime-dir / --userdata-dir), read by the launch engine.
    if (!LaunchParameters.PackageDirOverride.empty())  AppPaths::SetPackagePathOverride(LaunchParameters.PackageDirOverride);
    if (!LaunchParameters.RuntimeDirOverride.empty())  AppPaths::SetRuntimePathOverride(LaunchParameters.RuntimeDirOverride);
    if (!LaunchParameters.UserDataDirOverride.empty()) AppPaths::SetUserDataPathOverride(LaunchParameters.UserDataDirOverride);
    LogOut("main.cpp", (Portable ? "Portable mode — data dir: " : "Data dir: ") + AppDataPath.toStdString());

    //Single-instance guard (GUI and headless alike): VidyaGod may only run once at a time. This both
    //prevents two instances from fighting over the same runtime/TEMP and makes the stale-mount sweep
    //below safe — since we hold the lock, any leftover mounts must be from a crashed run, never a live
    //sibling. The fd is held for the whole process lifetime (released by the kernel on exit/crash).
    //--bypass-single-instance-lock: proceed even if the lock is held (e.g. a headless --resolve-only/--validate-nodes
    //check while the GUI is open). Skips the guard — so the stale-mount sweep below can no longer assume a leftover
    //mount is from a crashed run, not a live sibling; use it only for read-only/CLI runs you know are safe.
    //--cid is a PURE hash of files named on the command line: it starts no node, reads no data dir and mutates
    //nothing, so making it fight the running GUI for the lock would be pointless friction on the one command you
    //most want to run WHILE the GUI is up ("do these bytes still match what we published?"). It bypasses implicitly.
    bool BypassInstanceLock = false;
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--bypass-single-instance-lock" || std::string(argv[i]) == "--cid")
            BypassInstanceLock = true;

    //A run beside the app never takes the lock, even when it is free: it would keep the app itself from starting
    //while it runs (a harness's off-screen window, a sweep) — the app is the one the lock is for.
    std::string LockHolder;
    const bool InstanceLockHeld = !BypassInstanceLock
        && Platform::AcquireSingleInstanceLock((AppDataDir.absolutePath() + "/vidyagod.lock").toStdString(), &LockHolder);
    if (BypassInstanceLock)
        LogOut("main.cpp", "--bypass-single-instance-lock: running beside whatever holds the data dir, without its lock.");
    else if (!InstanceLockHeld)
    {
        //Started again while it runs (a second click on its icon): the running app's window comes forward, and this
        //one ends — as any single-window app does. Only an app too old to answer gets the "already running" box.
        if (!LaunchParameters.RunningHeadless)
        {
            nlohmann::ordered_json Reply;
            if (CommandServer::Send(AppDataDir.absolutePath().toStdString(), "app window", {{"show", true}}, Reply, 3000)
                && Reply.value("ok", false))
            {
                LogOut("main.cpp", "VidyaGod is already running: its window was brought forward.");
                return 0;
            }
        }
        LogErr("main.cpp", "Another instance of VidyaGod is already running — aborting."
                               + (LockHolder.empty() ? std::string() : " Held by " + LockHolder));
        if (!LaunchParameters.RunningHeadless)
        {
            QApplication ErrApp(argc, argv);
            QMessageBox::warning(nullptr, "VidyaGod is already running",
                                 QString("Another instance of VidyaGod is already running.\n\n"
                                         "Only one instance can run at a time.")
                                     + (LockHolder.empty() ? QString()
                                                           : QString("\n\nHeld by %1").arg(QString::fromStdString(LockHolder))));
        }
        return 1;
    }

    //A quit signal ends this process's game sessions properly (their Cleanup runs) before it quits.
    QuitSignals::Install();

    //Every session folder whose launch is gone — killed, crashed, the machine off — is cleared now; the per-launch
    //CleanStaleRuntime covers only the one instance about to run. Judged by each folder's owner lock, not by this
    //lock: another data root's VidyaGod shares the session root and may be playing right now. Only by what launches
    //(the GUI, a headless launch): a command that launches nothing (--cid, --validate-nodes, --resolve-only) changes
    //nothing here.
    if (!LaunchParameters.RunningHeadless
        || ((!LaunchParameters.LaunchNodeId.empty() || !LaunchParameters.LaunchTile.empty()) && !LaunchParameters.ResolveOnly))
        VfsMount::SweepDeadSessions(Sessions::Root());

    //Initialization of GlobalConfigJSON, the central data structure of the program.
    //All runner definitions, library entries, and user settings live here.
    nlohmann::ordered_json GlobalConfigJSON;
    if (!InitializeGlobalConfigJSON(&GlobalConfigJSON, &AppDataDir))
    {
        LogErr("main.cpp", "Fatal error. GlobalConfigJSON initialization failed, aborting.");
        return 1;
    }

    //Embedded IPFS node (libvgipfs): its private repo lives INSIDE the app data dir (<AppDataDir>/ipfs) so it shares
    //the lifecycle of the content it references (deleting the data dir wipes pins/refs = true clean slate).
    //Networking is OFF by default in the GUI and the node start is DEFERRED to after the window shows (it delays
    //startup) — MainWindow brings it up when the user enables networking. Headless CLI modes that actually need the
    //node (fetch/seed/import/publish/peer-id/--node launch) start it up front here; the path-only modes
    //(validate/list/resolve) and in-package launch never touch it.
    const std::string IpfsRepo = (AppDataDir.absolutePath() + "/IPFS").toStdString();
    const bool HeadlessNeedsNode =
        LaunchParameters.PrintPeerId || LaunchParameters.PrintPinLs || !LaunchParameters.UnpinCid.empty()
        || !LaunchParameters.DropRefCid.empty()
        || !LaunchParameters.FetchCid.empty() || !LaunchParameters.SeedDir.empty() || LaunchParameters.HealPins
        || LaunchParameters.DownloadAll
        || LaunchParameters.NetTest
        || !LaunchParameters.ImportRunnerId.empty() || !LaunchParameters.ImportPackageUid.empty()
        || !LaunchParameters.PublishPackageDir.empty() || !LaunchParameters.PublishCidDir.empty()
        || !LaunchParameters.PublishMetaSrc.empty()
        || !LaunchParameters.MintDir.empty() || !LaunchParameters.HydrateCid.empty()
        || !LaunchParameters.UpgradeSourceName.empty() || !LaunchParameters.VerifyCidArg.empty()
        || LaunchParameters.PrintPeerCode || LaunchParameters.PeerListOnly
        || !LaunchParameters.PeerAddCode.empty() || LaunchParameters.PeerServe
        || LaunchParameters.LanHarness
        || !LaunchParameters.LaunchNodeId.empty() || !LaunchParameters.LaunchTile.empty();
    //--offline: a headless run that must not bring up the node (a resolve sweep over a whole library would otherwise
    //start a libp2p node per call). Launch facts the node supplies (the virtual-LAN session vars) are then absent, as in
    //any launch with the node down.
    if (HeadlessNeedsNode && !LaunchParameters.Offline)
        IpfsWrapper::StartNode(IpfsRepo);   // non-fatal: a failed start just means fetches/seeds report errors

    //HEADLESS: print this node's peer ID + dialable addrs, then exit (so another node can --connect to it).
    //Headless CLI modes — extracted per family into src/cli/ (P6). First family that handles a mode
    //returns its exit code; -1 = not requested, fall through (ultimately to the GUI bring-up below).
    for (auto *Mode : { &CliModes::RunIpfsModes, &CliModes::RunContentModes,
                        &CliModes::RunMaintenanceModes, &CliModes::RunNodeLaunch })
        if (int Rc = (*Mode)(LaunchParameters, GlobalConfigJSON, AppDataDir); Rc >= 0)
            return Rc;

    //Initializing GUI. MAKE SURE THERE ARE NOT QT GUI-RELATED CALLS ABOVE THIS LINE OR THE PROGRAM WILL CRASH.
    //QApplication must be constructed before any QWidget or QPixmap usage;
    //headless code paths above deliberately avoid creating any Qt GUI objects.
    //---------------------------------------------------------------------------------------------------------
    QApplication Application(argc, argv);
    //One look, whatever the desktop's theme: Fusion on the app's navy palette, on every surface.
    Theme::Apply(Application);

    //Set a default font to ensure consistent spacing across desktop environments.
    Application.setFont(QFont("DejaVu Sans", 10));

    //Block accidental hover-scroll from mutating combo boxes app-wide (see WheelGuard).
    Application.installEventFilter(new WheelGuard(&Application));

    //Make every control addressable by name — to assistive technology (AT-SPI) and to the widget tests. Installed
    //BEFORE the main window so each widget is named as it is polished, including ones built later at runtime.
    A11yNames::Install(&Application);

    //Create and launch MainWindow. Passes GlobalConfigJSON and AppDataDir by pointer so
    //the window can persist changes (add/remove packages, save settings) to disk.

    //IN-PACKAGE MODE: the working dir is a self-contained package bundle → run JUST its PreLaunchWindow (no library
    //tabs, no IPFS node). Scan the bundle for its launchable nodes and open the prelaunch dialog on the first
    //presentable group. (Multi-game packages — a bundle with several groups — get a picker later; for now the first
    //group, which covers the common single-game-with-configs case.) The dialog's NodeIndex is this local, kept alive
    //by Application.exec().

    if (LaunchParameters.RunningInPackageDir)
    {
        NodeIndex PkgIndex;
        ManifestModel::ScanBundleNodes(LaunchParameters.HeadlessPackagePath.string(), PkgIndex);
        ManifestModel::DeriveFacts(PkgIndex);   // entries, runners and tiles are folded facts
        const auto Groups = Shelf::Tiles(PkgIndex);
        if (Groups.empty())
        {
            QMessageBox::critical(nullptr, "VidyaGod",
                "This folder has no launchable game in it (no variant presents a tile).");
            return 1;
        }
        //Multi-game bundle → a picker grid (clicking a game opens its PreLaunchWindow). Single game → straight to it.
        if (Groups.size() > 1)
        {
            GamePicker Picker(&GlobalConfigJSON, &PkgIndex);
            Picker.show();
            return Application.exec();
        }
        std::vector<std::string> GroupNodeIds;
        for (const Node *N : Groups.front().Rows) GroupNodeIds.push_back(N->NodeId);
        PreLaunchWindow Dialog(&GlobalConfigJSON, &PkgIndex, GroupNodeIds, Groups.front().Uid);
        Dialog.show();
        return Application.exec();
    }

    //Controller mode or the desktop window: --controller / --desktop, else Settings.Controller.Start (by default,
    //controller mode inside Steam's Game Mode — the Steam Deck's, a TV's Big Picture).
    const bool Controller = ControllerMode::StartsInController(GlobalConfigJSON, LaunchParameters.StartController, LaunchParameters.StartDesktop);
    MainWindow MainWindow(&GlobalConfigJSON, &AppDataDir, nullptr, true, Controller);   // the app's start: from the last index kept
    //The command socket: `VidyaGod <group> <command>` from any terminal runs here, on this window's live state.
    Command::Context CmdCtx;
    CmdCtx.Config = &GlobalConfigJSON;
    CmdCtx.AppDataDir = &AppDataDir;
    CmdCtx.Model = MainWindow.model();
    CmdCtx.Window = &MainWindow;
    CommandServer Commands(CmdCtx);
    //Beside the app (no lock), this window answers commands only while nothing else on the data dir listens: the app's
    //socket stays the app's (busy or not — the connection is taken before its loop runs), and an app started later
    //takes the socket over.
    bool Listened = false;
    if (!InstanceLockHeld)
    {
        QLocalSocket Listener;
        Listener.connectToServer(QString::fromStdString(CommandServer::SocketName(AppDataDir.absolutePath().toStdString())));
        Listened = Listener.waitForConnected(1000);
        Listener.abort();
    }
    if (Listened)
        LogOut("main.cpp", "the command socket stays with the instance already answering on this data dir");
    else if (std::string CErr; !Commands.Start(AppDataDir.absolutePath().toStdString(), &CErr))
        LogWarn("main.cpp", "the command socket is not up (" + CErr + ") — CLI commands cannot reach this window");
    MainWindow.startup(LaunchParameters.StartInTray);   // show(), or come up hidden if --tray / Start-in-tray / remembered
    return Application.exec();
}


// NO built-in package sources. Runners, shared libraries and games all arrive as IPNS sources the user ADDS — their
// own library (their peer code, which carries Games + Libraries + Runners in one signed index) on a new machine, or
// a peer's. The old compiled-in DefaultRunner/LibrarySourceCID constants are gone: content ships completely
// independently of the binary, so there is nothing here that a new content set would ever bump (project_ipns_peercode_library).

//Guarantees the GlobalConfig has the shape the app actually uses, seeding any missing piece:
//  LIBRARY (array of packages), Settings (object), Settings.PackageSources (the CID package sources).
//Runners (and every other shared package) come from the configured PackageSources.
//Returns true if it added anything, so the caller can persist a freshly-seeded config.
static bool EnsureGlobalConfigDefaults(nlohmann::ordered_json & gc)
{
    bool Changed = false;
    if (!gc.is_object())                                        { gc = nlohmann::ordered_json::object();             Changed = true; }
    if (!gc.contains("LIBRARY")  || !gc["LIBRARY"].is_array())  { gc["LIBRARY"]  = nlohmann::ordered_json::array();  Changed = true; }
    if (!gc.contains("Settings") || !gc["Settings"].is_object()){ gc["Settings"] = nlohmann::ordered_json::object(); Changed = true; }
    //Migration: git repositories were removed — drop any legacy Settings.Repositories (its LIBRARY/<repo> clones, if
    //any, become inert local dirs). Sharing is now solely via CID package sources.
    if (gc["Settings"].contains("Repositories")) { gc["Settings"].erase("Repositories"); Changed = true; }
    //PackageSources: ordered list of sources (IPNS peer-code addresses, or legacy folder CIDs) of dehydrated
    //packages, fetched into <DataRoot>/LIBRARY/<name> and indexed. NOTHING is seeded here: there are no built-in
    //sources any more. A fresh install starts empty; the user adds their own library (their peer code — it carries
    //runners, shared libraries and games in one signed index) or a peer's. Content ships independently of the binary.
    if (!gc["Settings"].contains("PackageSources") || !gc["Settings"]["PackageSources"].is_array())
    {
        gc["Settings"]["PackageSources"] = nlohmann::ordered_json::array();
        Changed = true;
    }
    return Changed;
}

//Loads GlobalConfig.JSON from AppDataDir (or starts empty if it does not exist), then ensures the
//config has the shape the app uses via EnsureGlobalConfigDefaults. The file is (re)written when it
//was freshly created or when a missing top-level key had to be seeded.
//Returns true on success (the engine-wide bool convention — the old inverted shell-style
//return was a foot-gun and is gone).
bool InitializeGlobalConfigJSON(nlohmann::ordered_json * GlobalConfigJSON, QDir * AppDataDir)
{
    QFile GlobalConfigFile(AppDataDir->filePath("GlobalConfig.JSON"));
    const bool Existed = GlobalConfigFile.exists();

    if (Existed && JSONOps::LoadJSON(&GlobalConfigFile, GlobalConfigJSON))
    {
        //LoadJSON returns non-zero on failure — don't silently overwrite a corrupt config.
        LogErr("main.cpp", "Failed to parse GlobalConfig.JSON, aborting.");
        return false;
    }
    if (!Existed) LogOut("main.cpp", "Config file not detected. Creating defaults...");

    const nlohmann::ordered_json AsRead = *GlobalConfigJSON;
    EnsureGlobalConfigDefaults(*GlobalConfigJSON);

    //Index the configured CID package sources: any already-fetched source dir (under LIBRARY) is scanned into the
    //un-hydrated LIBRARY index here. The FETCH of a not-yet-present source (e.g. the default runners on a first run)
    //needs the IPFS node online, so it happens later once networking is up (MainWindow::onNodeReady → syncSources, or
    //a headless mode that started the node). It may change the config.
    PackageCatalog::SyncPackageSources(*GlobalConfigJSON);

    //Written only when that changed it (or there was none): every command-line call starts here, and rewriting the
    //unchanged file each time raced two calls run at once.
    if ((!Existed || *GlobalConfigJSON != AsRead) && !AppPaths::ConfigReadOnly() && !JSONOps::SaveConfig(*GlobalConfigJSON, AppDataDir->absolutePath().toStdString()))
    {
        LogErr("main.cpp", "GlobalConfig.JSON could not be written.");
        return false;
    }

    LogSucc("main.cpp", "GlobalConfigJSON initialized successfully.");
    return true;
}

//True when CurrentPath is a package bundle (contains NODE_ID node files — see FSOps::CheckPackageValid).
bool IsRunningInPackageDir(const std::filesystem::path &CurrentPath)
{
    QDir Dir(QString::fromStdString(CurrentPath.string()));   // stack QDir — the old heap one leaked every call
    if (FSOps::CheckPackageValid(&Dir))
    {
        LogOut("main.cpp", "Running in PACKAGEDIR — opening its launcher (self-contained, no library/IPFS).");
        return true;
    }
    else
    {
        LogOut("main.cpp", "Running outside PACKAGEDIR, launching GUI.");
        return false;
    }
}

//Parses argc/argv sequentially.
//Recognized arguments:
//  --package <path>      : path to the package to run headlessly
//  --game <id>           : GAMEID string from the package's manifest
//  --component <id>      : COMPONENTID override (bypasses the game's default component)
//  --var KEY=VALUE       : override a CustomVar variable; may be repeated for multiple vars
//Unknown arguments are silently ignored.
LaunchParameters ParseCommandLineArguments(int argc, char* argv[])
{
    LaunchParameters RuntimeParameters;
    for (int i = 1; i < argc; i++)
    {
        std::string arg = argv[i];

        if (arg == "--package" && i + 1 < argc)
        {
            RuntimeParameters.HeadlessPackagePath = argv[++i];
            RuntimeParameters.HasHeadlessPackagePath = true;
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--node" && i + 1 < argc)
        {
            //Launch a launchable node from the global node graph (everything-is-a-node schema).
            RuntimeParameters.LaunchNodeId   = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--tile" && i + 1 < argc)
        {
            //Launch by what the shelf shows: a tile's UID, and optionally the variant (by its VARIANT name).
            RuntimeParameters.LaunchTile      = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--variant" && i + 1 < argc)
        {
            RuntimeParameters.LaunchVariant = argv[++i];
        }
        else if (arg == "--resolve-only" && i + 1 < argc)
        {
            //Resolve the node graph + dump ContainerParams to a file, then exit (no mount/launch).
            RuntimeParameters.LaunchNodeId   = argv[++i];
            RuntimeParameters.ResolveOnly    = true;
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--audit-packages")
        {
            //The LOUD counterpart to --validate-nodes: that one is static and has been clean for ages, while real
            //packages were quietly broken at resolve/apply time (Worms 4 logged an error on every launch for
            //months and only looked like a wrong aspect ratio).
            RuntimeParameters.AuditPackages   = true;
            RuntimeParameters.RunningHeadless = true;
            //Optional scope (same matching as --validate-nodes) — a full sweep is minutes, so make it iterable.
            if (i + 1 < argc && argv[i + 1][0] != '-') RuntimeParameters.ValidateScope = argv[++i];
        }
        else if (arg == "--validate-nodes")
        {
            RuntimeParameters.ValidateNodes   = true;
            RuntimeParameters.RunningHeadless = true;
            //Optional scope: `--validate-nodes <pkg>` validates only that package (UID / bundle dir / node id) and
            //its PARENTS closure — fast pre-publish check. Bare `--validate-nodes` still scans the whole catalog.
            if (i + 1 < argc && argv[i + 1][0] != '-') RuntimeParameters.ValidateScope = argv[++i];
        }
        else if (arg == "--fix-case-conflicts")
        {
            RuntimeParameters.FixCaseConflicts = true;
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--convert-delta-chain")
        {
            //Everything after this flag (until the next --option) is a version chain: base node first, then
            //each newer version to reduce to a .vgdelta over the one before it.
            while (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0)
                RuntimeParameters.ConvertDeltaChain.push_back(argv[++i]);
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--seed" && i + 1 < argc)
        {
            //Seed a folder's published content (LAYER/COVER SOURCE CIDs) into the IPFS node by reference, then exit.
            RuntimeParameters.SeedDir         = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--seed-covers" && i + 1 < argc)
        {
            //Re-pin ONLY the cover art (META.COVER refs) by reference — skips re-hashing the large game layers.
            RuntimeParameters.SeedDir         = argv[++i];
            RuntimeParameters.SeedCoversOnly  = true;
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--overwrite")
        {
            //Modifier for --seed/--seed-covers: re-reference every file (default is additive — only new/orphaned).
            RuntimeParameters.SeedOverwrite = true;
        }
        else if (arg == "--upgrade-source" && i + 2 < argc)
        {
            //Merge-upgrade a package source to a new collection CID: keeps hydrated content, demotes the old version.
            RuntimeParameters.UpgradeSourceName = argv[++i];
            RuntimeParameters.UpgradeSourceCid  = argv[++i];
            RuntimeParameters.RunningHeadless   = true;
        }
        else if (arg == "--dry-run")
        {
            RuntimeParameters.UpgradeSourceDryRun = true;
        }
        else if (arg == "--force")
        {
            RuntimeParameters.ForceOp = true;
        }
        else if (arg == "--cid" && i + 1 < argc)
        {
            //Takes a LIST: `--cid a.zip b.zip c.zip` (and is repeatable). Greedy up to the next --flag, because
            //hashing one file at a time is exactly the case you never have. Pure hash: no node, nothing seeded.
            while (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0)
                RuntimeParameters.CidPaths.push_back(argv[++i]);
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--verify-cid" && i + 1 < argc)
        {
            RuntimeParameters.VerifyCidArg    = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--net-test")
        {
            //Run the network/firewall diagnostic sweep headless and print one row per check. Exit 1 when any
            //check FAILS, so scripts (and the provision harness) can gate on it.
            RuntimeParameters.NetTest        = true;
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--heal")
        {
            //Re-point orphaned refs across all configured package sources + prune stale pins, then exit.
            RuntimeParameters.HealPins        = true;
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--fetch" && i + 2 < argc)
        {
            //Download-throughput probe: fetch a CID to a destination path then exit.
            RuntimeParameters.FetchCid         = argv[++i];
            RuntimeParameters.FetchDest        = argv[++i];
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--fetch-dir" && i + 2 < argc)
        {
            //Recursively materialize a FOLDER CID to a destination dir then exit (verifies add-by-CID node files).
            RuntimeParameters.FetchCid         = argv[++i];
            RuntimeParameters.FetchDest        = argv[++i];
            RuntimeParameters.FetchDirMode     = true;
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--download-all")
        {
            //Sync all package sources then hydrate EVERY catalog package (content + resolved runner chains) through
            //the real DownloadQueue, then exit. Full-mirror / pre-seed of an install from its sources.
            RuntimeParameters.DownloadAll     = true;
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--peer-id")
        {
            RuntimeParameters.PrintPeerId      = true;
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--pin-ls")
        {
            RuntimeParameters.PrintPinLs       = true;
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--unpin" && i + 1 < argc)
        {
            RuntimeParameters.UnpinCid         = argv[++i];
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--drop-ref" && i + 1 < argc)
        {
            RuntimeParameters.DropRefCid       = argv[++i];
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--peer-code")
        {
            RuntimeParameters.PrintPeerCode  = true;
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--peer-ls")
        {
            RuntimeParameters.PeerListOnly   = true;
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--peer-add" && i + 1 < argc)
        {
            RuntimeParameters.PeerAddCode    = argv[++i];
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--peer-serve")
        {
            RuntimeParameters.PeerServe      = true;
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--peer-nick" && i + 1 < argc)
        {
            RuntimeParameters.PeerNick       = argv[++i];
        }
        else if (arg == "--peer-secs" && i + 1 < argc)
        {
            RuntimeParameters.PeerSecs       = std::max(1, std::atoi(argv[++i]));
        }
        else if (arg == "--lan")
        {
            RuntimeParameters.LanHarness       = true;
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--overlay")
        {
            RuntimeParameters.OverlayUp        = true;
        }
        else if (arg == "--overlay-exec" && i + 1 < argc)
        {
            //Bring up the sandboxed overlay TUN and run this command inside it until it exits (stability harness).
            RuntimeParameters.OverlayUp        = true;
            RuntimeParameters.OverlayExec      = argv[++i];
            RuntimeParameters.LanHarness       = true;
        }
        else if (arg == "--tray")            // come up hidden in the tray (the start-on-login autostart entry uses this)
        {
            RuntimeParameters.StartInTray = true;
        }
        else if (arg == "--controller")      // come up in controller mode (a Steam shortcut's launch option)
        {
            RuntimeParameters.StartController = true;
        }
        else if (arg == "--desktop")         // come up in the desktop window, even inside Steam's Game Mode
        {
            RuntimeParameters.StartDesktop = true;
        }
        else if (arg == "--data-dir" && i + 1 < argc)
        {
            RuntimeParameters.DataDir          = argv[++i];
        }
        else if ((arg == "--log" || arg == "-log") && i + 1 < argc)
        {
            //Redirect ALL process stderr (C++ std::cerr + the Go node's os.Stderr — same fd 2) to this file, and
            //turn verbose logging on. Applied EARLY in main() so it captures the whole run.
            RuntimeParameters.LogFilePath      = argv[++i];
        }
        else if (arg == "--package-dir" && i + 1 < argc)
        {
            RuntimeParameters.PackageDirOverride = argv[++i];
        }
        else if (arg == "--runtime-dir" && i + 1 < argc)
        {
            RuntimeParameters.RuntimeDirOverride = argv[++i];
        }
        else if (arg == "--userdata-dir" && i + 1 < argc)
        {
            RuntimeParameters.UserDataDirOverride = argv[++i];
        }
        else if (arg == "--connect" && i + 1 < argc)
        {
            //Dial a known peer (full /p2p/ multiaddr) before fetching — direct peering / controlled benchmark.
            RuntimeParameters.ConnectAddr      = argv[++i];
            RuntimeParameters.RunningHeadless  = true;
        }
        else if (arg == "--offline")
        {
            RuntimeParameters.Offline = true;
        }
        else if ((arg == "--mark-golden" || arg == "--unmark-golden") && i + 1 < argc)
        {
            RuntimeParameters.GoldenOn        = arg == "--mark-golden";
            RuntimeParameters.GoldenUid       = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--list-nodes")
        {
            RuntimeParameters.ListNodes       = true;
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--var" && i + 1 < argc)
        {
            //Expects KEY=VALUE format; silently skips malformed entries without '='.
            std::string kv = argv[++i];
            auto eq = kv.find('=');
            if (eq != std::string::npos)
                RuntimeParameters.VariableOverrides[kv.substr(0, eq)] = kv.substr(eq + 1);
        }
        else if (arg == "--instance" && i + 1 < argc)
        {
            RuntimeParameters.InstanceName = argv[++i];
        }
        else if (arg == "--entrypoint" && i + 1 < argc)
        {
            RuntimeParameters.Entrypoint = argv[++i];
        }
        else if (arg == "--graft" && i + 1 < argc)
        {
            //A graft to apply (its CID or LABEL); repeat for more — the order given is the order applied (later wins).
            if (!RuntimeParameters.Grafts) RuntimeParameters.Grafts.emplace();
            RuntimeParameters.Grafts->push_back(argv[++i]);
        }
        else if (arg == "--no-grafts")
        {
            RuntimeParameters.Grafts.emplace();                       // an explicitly empty list: not even the pre-ticked
        }
        else if (arg == "--import-runner" && i + 1 < argc)
        {
            RuntimeParameters.ImportRunnerId = argv[++i];
        }
        else if (arg == "--import-package" && i + 1 < argc)
        {
            RuntimeParameters.ImportPackageUid = argv[++i];
        }
        else if (arg == "--publish" && i + 1 < argc)
        {
            RuntimeParameters.PublishPackageDir = argv[++i];
        }
        else if (arg == "--publish-to" && i + 1 < argc)
        {
            RuntimeParameters.PublishToDir = argv[++i];
        }
        else if (arg == "--publish-cid" && i + 1 < argc)
        {
            RuntimeParameters.PublishCidDir  = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--publish-meta" && i + 1 < argc)
        {
            RuntimeParameters.PublishMetaSrc = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--mint" && i + 1 < argc)
        {
            RuntimeParameters.MintDir         = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--hydrate" && i + 1 < argc)
        {
            RuntimeParameters.HydrateCid      = argv[++i];
            RuntimeParameters.RunningHeadless = true;
        }
        else if (arg == "--hydrate-dest" && i + 1 < argc)
        {
            RuntimeParameters.HydrateDest     = argv[++i];
        }
        else if (arg == "--runner" && i + 1 < argc)
        {
            //Repeatable: each --runner appends one link to the daisy-chain (innermost→outermost).
            RuntimeParameters.RunnerChain.push_back(argv[++i]);
        }
    }
    return RuntimeParameters;
}
