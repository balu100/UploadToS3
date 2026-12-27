#define PACKAGE_BUILD
#include "../src/UploadToS3.cpp"

#include <iostream>
#include <thread>

namespace
{
void Require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

template <typename Callback>
void RequireError(Callback callback, const std::wstring& expected)
{
    std::wstring error;
    try
    {
        callback();
    }
    catch (const std::exception& exception)
    {
        error = Utf8OrAnsiToWide(exception.what());
    }
    Require(error.find(expected) != std::wstring::npos, "Expected error was not raised");
}

struct TestDirectory
{
    fs::path path;

    TestDirectory()
    {
        GUID guid{};
        Require(SUCCEEDED(CoCreateGuid(&guid)), "GUID creation failed");
        path = GetBaseDirectory() / (L"test-files-" + GuidToString(guid, false));
        fs::create_directory(path);
    }

    ~TestDirectory()
    {
        std::error_code error;
        if (fs::weakly_canonical(path.parent_path(), error) == fs::weakly_canonical(GetBaseDirectory(), error) &&
            path.filename().wstring().rfind(L"test-files-", 0) == 0)
        {
            fs::remove_all(path, error);
        }
    }

    fs::path File(const wchar_t* name)
    {
        const fs::path file = path / name;
        fs::create_directories(file.parent_path());
        WriteUtf8File(file, L"offline test fixture");
        return file;
    }
};

AppConfig TestConfig(const fs::path& directory)
{
    AppConfig config;
    config.baseDir = directory;
    config.s5cmdPath = GetModulePath();
    config.credentialsPath = directory / L"unused-test-credentials.ini";
    config.endpointUrl = L"mock://offline";
    config.publicBaseUrl = L"https://example.invalid";
    config.bucket = L"test";
    config.region = L"auto";
    return config;
}

void WriteStdout(const std::string& value)
{
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), value.data(), static_cast<DWORD>(value.size()), &written, nullptr);
}

int FakeChild(const std::wstring& mode)
{
    WriteStdout("PID=" + std::to_string(GetCurrentProcessId()) + "\n");
    if (mode == L"quiet")
    {
        Sleep(250);
        return 0;
    }
    if (mode == L"failure")
    {
        WriteStdout("ERROR: simulated offline failure\n");
        return 7;
    }
    if (mode == L"finalizing")
    {
        WriteStdout("100.00% 100 B / 100 B (1 MB/s)\r");
        Sleep(300);
        return 0;
    }
    if (mode == L"stall" || mode == L"finalizing-hang")
    {
        for (;;)
        {
            WriteStdout(mode == L"stall" ? "50.00% 50 B / 100 B (0 B/s)\r" : "100.00% 100 B / 100 B (0 B/s)\r");
            // Redraw output and CPU use must not keep a stalled transfer alive.
            const ULONGLONG until = GetTickCount64() + 15;
            while (GetTickCount64() < until) {}
            Sleep(20);
        }
    }
    WriteStdout("10.00% 10 B / 100 B (1 MB/s)\r");
    Sleep(30);
    WriteStdout("100.00% 100 B / 100 B (1 MB/s)\r");
    Sleep(30);
    return 0;
}

int FakeUpload(int argc, wchar_t* argv[])
{
    if (std::wstring(argv[5]) == L"head")
    {
        const std::wstring target(argv[argc-1]);
        if (target.ends_with(L"denied.txt")) { WriteStdout("AccessDenied"); return 1; }
        if (target.ends_with(L"_1.txt")) { WriteStdout("ERROR \"head --raw=true " + WideToUtf8(target) + "\": given object " + WideToUtf8(target) + " not found\n"); return 1; }
        return 0;
    }
    const fs::path source(argv[argc - 2]);
    const std::wstring name = source.filename().wstring();
    bool progress = false, raw = false, tunedConcurrency = false, tunedPartSize = false;
    for (int index = 1; index < argc; ++index)
    {
        const std::wstring argument(argv[index]);
        progress |= argument == L"--show-progress";
        raw |= argument == L"--raw";
        if (argument == L"--concurrency")
        {
            tunedConcurrency = index + 1 < argc && std::wstring(argv[index + 1]) == L"2";
            if (name != L"tuned.txt") return 9;
        }
        if (argument == L"--part-size")
        {
            tunedPartSize = index + 1 < argc && std::wstring(argv[index + 1]) == L"64";
            if (name != L"tuned.txt") return 9;
        }
    }
    if (!progress || (name == L"tuned.txt" && (!tunedConcurrency || !tunedPartSize)) ||
        (name.find(L'[') != std::wstring::npos && !raw))
    {
        WriteStdout("ERROR: upload arguments changed unexpectedly\n");
        return 9;
    }
    if (name.find(L"fail") != std::wstring::npos)
    {
        return FakeChild(L"failure");
    }
    if (name.find(L"cancel") != std::wstring::npos)
    {
        WriteUtf8File(source.parent_path() / L"cancel-started", L"ready");
        return FakeChild(L"stall");
    }
    return FakeChild(L"success");
}

void TestProgressAndWatchdog()
{
    auto parsed = TryParseS5cmdProgress(L"\x1b[2K49.50% \u2501\u2501 3.76 GB / 7.59 GB (34.17 MB/s) 3m42s (1/1)\r");
    Require(parsed && parsed->percentage == 49 && parsed->exactPercentage == 49.5, "Precise progress parsing failed");
    Require(std::abs(parsed->transferredBytes - 3760000000.0L) < 1, "Transferred bytes were not parsed");
    Require(!TryParseS5cmdProgress(L"ERROR cp 100%.txt"), "Filename was mistaken for transfer progress");
    Require(!TryParseS5cmdProgress(L"100.01% 100 B / 100 B"), "Invalid percentage accepted");
    Require(!TryParseS5cmdProgress(L"5.00% -10 B / 100 B"), "Negative byte count accepted");
    Require(!TryParseS5cmdProgress(L"NaN% 100 B / 100 B"), "Non-finite percentage accepted");
    Require(TryParseS5cmdProgress(L"100.00% 0 B / 0 B")->percentage == 100, "Empty file progress failed");
    Require(TryParseS5cmdProgress(L"50.00% 1 KiB / 2 KiB")->transferredBytes == 1024, "Binary units failed");
    Require(TryParseS5cmdProgress(L"10.00% 10 B / 100 B\r50.00%")->exactPercentage == 10, "Split frame discarded previous progress");

    using namespace std::chrono_literals;
    const UploadWatchdog::Clock::time_point start{};
    UploadWatchdog watchdog(start, { 100ms, 500ms });
    watchdog.Observe(*parsed, start + 50ms);
    watchdog.Observe(*parsed, start + 130ms);
    Require(watchdog.TimedOut(start + 151ms), "Duplicate redraw reset stall timer");
    parsed->exactPercentage = 49.51;
    watchdog.Observe(*parsed, start + 150ms);
    Require(!watchdog.TimedOut(start + 240ms), "Fractional percentage advance was ignored");
    parsed->transferredBytes += 1;
    watchdog.Observe(*parsed, start + 230ms);
    Require(!watchdog.TimedOut(start + 320ms), "Byte advance was ignored");
    parsed->exactPercentage = 100;
    watchdog.Observe(*parsed, start + 300ms);
    Require(watchdog.IsFinalizing() && !watchdog.TimedOut(start + 450ms), "Finalization used the transfer deadline");
    watchdog.Observe(*parsed, start + 700ms);
    Require(watchdog.TimedOut(start + 801ms), "Finalization redraw reset the deadline");
    Require(UploadWatchdog(start, { 100ms, 500ms }).TimedOut(start + 100ms), "Silent startup has no deadline");
}

void TestUrlsAndPlans()
{
    TestDirectory directory;
    AppConfig config = TestConfig(directory.path);
    config.prefix = L"uploads";
    const fs::path special = directory.File(L"a #\u00e9[1].txt");
    auto plan = BuildUploadPlan({ special }, config);
    Require(plan[0].objectKey == L"uploads/a_#\u00e9[1].txt", "Object key compatibility changed");
    Require(plan[0].finalUrl == L"https://example.invalid/test/uploads/a_%23%C3%A9%5B1%5D.txt", "URL encoding failed");
    directory.File(L"folder/nested/one.txt");
    directory.File(L"folder/two.txt");
    plan = BuildUploadPlan({ directory.path / L"folder" }, config);
    Require(plan.size() == 2, "Recursive folder plan failed");
    Require(plan[0].objectKey.rfind(L"uploads/folder/", 0) == 0, "Folder structure changed");
    RequireError([&]() { BuildUploadPlan({ directory.File(L"a b.txt"), directory.File(L"a_b.txt") }, config); }, L"duplicate S3 key");
}

void TestScanCancellation()
{
    TestDirectory directory;
    AppConfig config = TestConfig(directory.path);
    HANDLE cancel = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    RequireError([&]() { BuildUploadPlan({ directory.path }, config, cancel); }, kCancellationMessage);
    ResetEvent(cancel);
    for (int index = 0; index < 256; ++index)
    {
        const std::wstring name = L"folder/" + std::to_wstring(index) + L".txt";
        directory.File(name.c_str());
    }
    size_t scanned = 0;
    RequireError([&]()
    {
        BuildUploadPlan({ directory.path / L"folder" }, config, cancel, [&](size_t count)
        {
            scanned = count;
            SetEvent(cancel);
        });
    }, kCancellationMessage);
    CloseHandle(cancel);
    Require(scanned == 128, "Folder scan ignored cancellation");
}

void TestManifests()
{
    TestDirectory directory;
    const fs::path input = directory.File(L"selected.txt");
    const fs::path manifest = directory.path / L"user-manifest.txt";
    WriteUtf8File(manifest, input.wstring() + L"\r\n");
    Require(ReadManifestSelections(manifest).size() == 1, "User manifest was not read");
    Require(fs::exists(manifest) && fs::exists(directory.path), "User manifest or directory was deleted");
    RequireError([&]() { ReadManifestSelections(manifest, true); }, L"not an app-owned");
    Require(fs::exists(manifest), "Unowned manifest was deleted");

    const fs::path owned = WriteSelectionManifest({ input });
    Require(IsOwnedSelectionManifest(owned), "Generated manifest failed ownership validation");
    Require(ReadManifestSelections(owned, true).size() == 1, "Owned manifest was not read");
    Require(!fs::exists(owned.parent_path()), "Consumed owned manifest was not cleaned");

    const fs::path nonempty = WriteSelectionManifest({ input });
    WriteUtf8File(nonempty.parent_path() / L"keep.txt", L"do not delete");
    ReadManifestSelections(nonempty, true);
    Require(fs::exists(nonempty.parent_path() / L"keep.txt"), "Manifest cleanup deleted unrelated content");
    fs::remove(nonempty.parent_path() / L"keep.txt");
    fs::remove(nonempty.parent_path());

    wchar_t program[] = L"UploadToS3.exe", option[] = L"--owned-manifest";
    std::wstring path = manifest.wstring();
    wchar_t* arguments[] = { program, option, path.data() };
    Require(ParseArguments(3, arguments).ownedManifest, "Internal manifest flag was not parsed");
}

void TestProcessRunner()
{
    using namespace std::chrono_literals;
    const std::wstring exe = GetModulePath();
    HANDLE child = nullptr;
    HANDLE cancelReady = nullptr;
    auto output = [&](const std::wstring& value)
    {
        const size_t marker = value.find(L"PID=");
        if (child == nullptr && marker != std::wstring::npos)
        {
            const DWORD pid = std::stoul(value.substr(marker + 4));
            child = OpenProcess(SYNCHRONIZE, FALSE, pid);
            if (child == nullptr)
            {
                std::cerr << "Cannot open mock child " << pid << ", Win32 error " << GetLastError() << std::endl;
            }
            if (cancelReady != nullptr) SetEvent(cancelReady);
        }
    };
    auto expectDeadChild = [&]()
    {
        Require(child != nullptr, "Mock child PID was not captured or its handle could not be opened");
        Require(WaitForSingleObject(child, 1000) == WAIT_OBJECT_0, "Runner left a child process alive");
        CloseHandle(child);
        child = nullptr;
    };
    RequireError([&]()
    {
        RunProcessWithHeartbeat(exe, { L"--mock-child", L"stall" }, GetBaseDirectory(), {}, nullptr,
            []() {}, output, true, { 150ms, 1500ms });
    }, L"appears stalled");
    expectDeadChild();

    RequireError([&]()
    {
        RunProcessWithHeartbeat(exe, { L"--mock-child", L"finalizing-hang" }, GetBaseDirectory(), {}, nullptr,
            []() {}, output, true, { 150ms, 250ms });
    }, L"server did not confirm");
    expectDeadChild();

    const auto result = RunProcessWithHeartbeat(exe, { L"--mock-child", L"finalizing" }, GetBaseDirectory(), {}, nullptr,
        []() {}, [](const std::wstring&) {}, true, { 150ms, 1500ms });
    Require(result.exitCode == 0 && result.output.find(L"100.00%") != std::wstring::npos, "Server finalization was prematurely terminated");
    Require(RunProcessWithHeartbeat(exe, { L"--mock-child", L"quiet" }, GetBaseDirectory(), {}, nullptr,
        []() {}, [](const std::wstring&) {}, false, { 10ms, 10ms }).exitCode == 0, "Upload timeout leaked into ordinary tools");

    HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    cancelReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread cancelling([&]() { WaitForSingleObject(cancelReady, 5000); SetEvent(cancel); });
    RequireError([&]()
    {
        RunProcessWithHeartbeat(exe, { L"--mock-child", L"stall" }, GetBaseDirectory(), {}, cancel,
            []() {}, output, true);
    }, kCancellationMessage);
    cancelling.join();
    CloseHandle(cancel);
    CloseHandle(cancelReady);
    cancelReady = nullptr;
    expectDeadChild();

    std::string captured;
    const std::string large(kProcessOutputLimit * 4, 'x');
    AppendCapturedOutput(captured, large.data(), large.size());
    Require(captured.size() <= kProcessOutputLimit, "Process diagnostics grew without bounds");
    AppendCapturedOutput(captured, "tail", 4);
    Require(captured.ends_with("tail"), "Bounded diagnostics lost the latest output");
}

std::unique_ptr<BatchResult> RunBatch(const std::vector<fs::path>& selections, const AppConfig& config,
    HANDLE cancel, std::atomic<bool>& cancelled)
{
    HWND window = CreateWindowExW(0, L"STATIC", L"Offline test", 0, 0, 0, 1, 1,
        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(window != nullptr, "Test window creation failed");
    UploadWindowState state;
    state.hwnd = window;
    state.cancelEvent = cancel;
    state.cancelRequested = cancelled.load();
    auto* context = new UploadRunContext();
    context->ui = &state;
    context->config = config;
    context->selections = selections;
    UploadWorkerThread(context);
    std::unique_ptr<BatchResult> result;
    MSG message{};
    while (PeekMessageW(&message, window, WM_APP, WM_APP + 20, PM_REMOVE))
    {
        if (message.message == WMU_RESULT) result.reset(reinterpret_cast<BatchResult*>(message.lParam));
        else if (message.message == WMU_SET_CURRENT || message.message == WMU_SET_STATUS)
            delete reinterpret_cast<std::wstring*>(message.lParam);
        else delete reinterpret_cast<ProgressPayload*>(message.lParam);
    }
    DestroyWindow(window);
    Require(result != nullptr, "Worker did not return batch results");
    return result;
}

void TestBatchResults()
{
    TestDirectory directory;
    AppConfig config = TestConfig(directory.path);
    std::atomic<bool> cancelled = false;
    HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const fs::path first = directory.File(L"success.txt");
    const fs::path failed = directory.File(L"fail.txt");
    const fs::path third = directory.File(L"unattempted.txt");
    auto result = RunBatch({ first, failed, third }, config, cancel, cancelled);
    Require(result->uploaded.size() == 1 && result->planned == 3 && result->attempted == 2, "Partial batch counts are wrong");
    Require(!result->cancelled && !result->error.empty() && result->interruptedItem->sourcePath == failed, "Failed item was not preserved");
    Require(BuildUploadedUrls(*result) == L"https://example.invalid/test/success.txt", "Failed files appeared in copied links");
    Require(result->pending.size() == 2 && result->pending[0].sourcePath == failed &&
        result->pending[1].sourcePath == third, "Retry included completed files");
    const std::wstring summary = BuildBatchSummary(*result, false);
    Require(summary.find(L"Not attempted: 1") != std::wstring::npos && summary.find(L"Could not copy") != std::wstring::npos,
        "Partial result summary or clipboard failure is misleading");

    result = RunBatch({ directory.File(L"brackets[1].txt") }, config, cancel, cancelled);
    Require(result->uploaded.size() == 1 && result->error.empty(), "Literal bracket filename upload failed");
    config.s5cmdConcurrency = L"2";
    config.s5cmdPartSize = L"64";
    result = RunBatch({ directory.File(L"tuned.txt") }, config, cancel, cancelled);
    Require(result->uploaded.size() == 1 && result->error.empty(), "Optional transfer tuning was lost");
    config.s5cmdConcurrency.clear();
    config.s5cmdPartSize.clear();
    config.overwrite = L"skip";
    result = RunBatch({first}, config, cancel, cancelled);
    Require(result->skipped == 1 && result->pending.empty() && result->uploaded.empty(), "Skip failed");
    config.overwrite = L"rename";
    result = RunBatch({first}, config, cancel, cancelled);
    Require(result->uploaded.size() == 1 && result->uploaded[0].objectKey == L"success_1.txt", "Rename failed");
    result = RunBatch({directory.File(L"denied.txt")}, config, cancel, cancelled);
    Require(!result->error.empty() && result->uploaded.empty(), "Access denied must stop upload");
    config.overwrite = L"replace";

    std::thread cancelling([&]()
    {
        const auto deadline = GetTickCount64() + 5000;
        while (!fs::exists(directory.path / L"cancel-started") && GetTickCount64() < deadline) Sleep(10);
        SetEvent(cancel);
    });
    result = RunBatch({ first, directory.File(L"cancel.txt"), third }, config, cancel, cancelled);
    cancelling.join();
    CloseHandle(cancel);
    Require(result->cancelled && result->uploaded.size() == 1 && result->attempted == 2, "Cancellation lost successful batch results");
}

void TestComLifetime()
{
    Require(g_comObjectCount.load() == 0, "Unexpected initial COM object count");
    auto* factory = new UploadToS3ClassFactory();
    Require(g_comObjectCount.load() == 0, "Class factory prevents idle shutdown");
    IExplorerCommand* command = nullptr;
    Require(SUCCEEDED(factory->CreateInstance(nullptr, __uuidof(IExplorerCommand), reinterpret_cast<void**>(&command))), "COM command creation failed");
    Require(g_comObjectCount.load() == 1, "Live COM command is not counted");
    factory->LockServer(TRUE);
    Require(g_comLockCount.load() == 1, "Server lock was not counted");
    factory->LockServer(FALSE);
    command->Release();
    factory->Release();
    Require(g_comObjectCount.load() == 0 && g_comLockCount.load() == 0, "COM lifetime counts did not return to zero");
    const auto result = RunProcess(GetModulePath(), { L"--com-idle-child" }, GetBaseDirectory());
    Require(result.exitCode == 0, "Idle COM server did not shut down cleanly");
}

void TestSparsePackagePacking()
{
    TestDirectory directory;
    const fs::path packageDir = directory.path / L"package";
    const fs::path msixPath = directory.path / L"UploadToS3.identity.msix";
    CreatePackageAssets(packageDir);
    const fs::path makeAppx = FindWindowsKitTool(L"makeappx.exe");
    Require(!fs::exists(packageDir / L"UploadToS3.exe"), "Sparse-package test accidentally includes the executable");
    const auto packed = PackIdentityPackage(makeAppx, packageDir, msixPath, directory.path);
    if (packed.exitCode != 0)
    {
        throw MakeError(L"Sparse identity package packing failed:\r\n" + packed.output);
    }
    Require(fs::file_size(msixPath) > 0, "MakeAppx did not produce an identity package");
    const fs::path unpackedDir = directory.path / L"unpacked";
    const auto unpacked = RunProcess(makeAppx.wstring(),
        { L"unpack", L"/o", L"/nv", L"/p", msixPath.wstring(), L"/d", unpackedDir.wstring() }, directory.path);
    if (unpacked.exitCode != 0)
    {
        throw MakeError(L"MakeAppx could not read back its sparse package:\r\n" + unpacked.output);
    }
    const std::wstring manifest = ReadTextFile(unpackedDir / L"AppxManifest.xml");
    Require(manifest.find(L"<uap10:AllowExternalContent>true</uap10:AllowExternalContent>") != std::wstring::npos,
        "Package lost its external-location declaration");
    Require(manifest.find(L"windows.fileExplorerContextMenus") != std::wstring::npos &&
        manifest.find(L"windows.comServer") != std::wstring::npos, "Package lost the Explorer COM menu extensions");
    Require(!fs::exists(unpackedDir / L"UploadToS3.exe"), "Identity package unexpectedly embeds the executable");
}

void TestInstallerModules()
{
    TestDirectory directory;
    const auto file = directory.path / L"identity.msix";
    WriteBinaryFile(file, EmbeddedBytes(201));
    const auto status = PackageCommand(
        L"$s=Get-AuthenticodeSignature -LiteralPath '" + EscapePowerShellSingleQuoted(file.wstring()) +
        L"'; if (!$s.SignerCertificate) { throw 'Missing package signer' }; "
        L"$null=Get-AppxPackage -Name Balazs.UploadToS3; "
        L"if ($env:PSModulePath -ne ($PSHOME+'\\Modules')) { throw 'Inherited module paths' }; 'OK'");
    Require(status == L"OK", "Installer module isolation failed");
}

int LiveFixtures(const fs::path& app, const fs::path& fixtures, const std::wstring& prefix, bool batch)
{
    if (!prefix.starts_with(L"uploadtos3-check-") || prefix.size()!=49) return 2;
    AppConfig config = LoadAppConfig(app / L"UploadToS3.exe");
    config.baseDir = GetBaseDirectory().parent_path();
    config.prefix = prefix;
    config.verify = batch;
    config.batch = batch;
    std::vector<fs::path> paths;
    for (int i=0;i<12;++i)
    {
        auto path=fixtures/(std::to_wstring(i)+L".txt");
        if (ReadTextFile(path)!=L"UploadToS3 integration test") return 3;
        paths.push_back(path);
    }
    std::atomic<bool> cancelled=false;
    HANDLE event=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    auto result=RunBatch(paths,config,event,cancelled);
    CloseHandle(event);
    std::cout << "Uploaded " << result->uploaded.size() << " pending " << result->pending.size() << std::endl;
    return result->uploaded.size()==paths.size() && result->pending.empty() ? 0 : 1;
}

void TestV2()
{
    TestDirectory dir;
    auto ini = dir.path / L"sample.ini";
    WriteUtf8File(ini, L"[default]\naws_access_key_id=test\naws_secret_access_key=testonly\n");
    ProtectProfile(ini);
    Require(!fs::exists(ini), "Plaintext profile retained");
    AppConfig secure;
    secure.credentialsPath = ini;
    ReadProtectedProfile(secure);
    Require(TransferEnvironment(secure).at(L"AWS_ACCESS_KEY_ID") == L"test", "DPAPI roundtrip failed");
    Require(UseResume(secure, 1024ULL*1024*1024), "Large file should resume");
    Require(!UseResume(secure, 1024), "Tiny file used multipart");
    Require(!UseBatch(secure, 3) && UseBatch(secure, 32), "Wrong batch threshold");
    Require(OverallPercent(1, 999, 50, 1000) == 50, "Progress should be weighted by bytes");
    Require(OverallPercent(1, 999, 0, 1000) == 0, "Tiny file counted as half of a batch");
    Require(TimeoutSeconds(L"150", 5) == 150, "Custom timeout ignored");
    RequireError([] { TimeoutSeconds(L"0", 5); }, L"timeout");
    RequireError([] { TimeoutSeconds(L"3x", 5); }, L"timeout");
    Require(AlternateKey(L"folder/a.txt", 2) == L"folder/a_2.txt", "Rename lost folder");
    Require(AlternateKey(L"a.b/.file", 1) == L"a.b/.file_1", "Hidden filename broken");
    Require(EmbeddedBytes(201).size() > 1000 && EmbeddedBytes(202).size() > 200, "Missing installer resources");
}

void TestWindowLayout(bool live)
{
    WNDCLASSW windowClass{};
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpfnWndProc = ProgressWindowProc;
    windowClass.lpszClassName = kWindowClassName;
    RegisterClassW(&windowClass);
    INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&controls);
    auto* state = new UploadWindowState();
    state->cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HWND window = CreateWindowExW(0, kWindowClassName, L"Hidden layout test", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        0, 0, 560, 300, nullptr, nullptr, GetModuleHandleW(nullptr), state);
    Require(window != nullptr, "Progress window creation failed");
    RECT client{};
    GetClientRect(window, &client);
    for (HWND child : { state->details, state->retryButton, state->buttonCancel, state->buttonCopyLinks, state->buttonOpenLog })
    {
        RECT bounds{};
        GetWindowRect(child, &bounds);
        MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&bounds), 2);
        Require(bounds.left >= 0 && bounds.top >= 0 && bounds.right <= client.right && bounds.bottom <= client.bottom,
            "Status or button is clipped outside the client area");
    }
    auto render = [&](const char* name) {
        if (!GetEnvironmentVariableW(L"UPLOAD_TEST_RENDER",nullptr,0)) return;
        BITMAPINFO info{};
        auto& header = info.bmiHeader;
        header.biSize = sizeof(header);
        header.biWidth = client.right;
        header.biHeight = client.bottom;
        header.biPlanes = 1;
        header.biBitCount = 32;
        void* pixels = nullptr;
        auto dc = CreateCompatibleDC(nullptr);
        auto bmp = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        auto old = SelectObject(dc, bmp);
        SendMessageW(window, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
        for (auto child = GetWindow(window,GW_CHILD); child; child = GetWindow(child,GW_HWNDNEXT))
        {
            if (!(GetWindowLongPtrW(child,GWL_STYLE) & WS_VISIBLE)) continue;
            RECT r{};
            GetWindowRect(child,&r);
            MapWindowPoints(nullptr,window,reinterpret_cast<POINT*>(&r),2);
            int saved = SaveDC(dc);
            SetViewportOrgEx(dc,r.left,r.top,nullptr);
            HRGN mask = CreateRectRgn(0,0,0,0);
            if (GetWindowRgn(child,mask) != ERROR)
            {
                OffsetRgn(mask,r.left,r.top);
                SelectClipRgn(dc,mask);
            }
            DeleteObject(mask);
            SendMessageW(child,WM_PRINT,reinterpret_cast<WPARAM>(dc),PRF_CLIENT|PRF_NONCLIENT|PRF_ERASEBKGND);
            RestoreDC(dc,saved);
        }
        GdiFlush();
        BITMAPFILEHEADER file{};
        file.bfType = 0x4d42;
        file.bfOffBits = sizeof(file) + sizeof(header);
        file.bfSize = file.bfOffBits + 4 * client.right * client.bottom;
        std::ofstream out(GetBaseDirectory() / name, std::ios::binary);
        out.write(reinterpret_cast<char*>(&file), sizeof(file));
        out.write(reinterpret_cast<char*>(&header), sizeof(header));
        out.write(static_cast<char*>(pixels), file.bfSize - file.bfOffBits);
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
    };
    SendMessageW(window,WMU_SET_CURRENT,0,reinterpret_cast<LPARAM>(new std::wstring(L"Uploading: Windows 11 Business.iso")));
    SendMessageW(window,WMU_SET_STATUS,0,reinterpret_cast<LPARAM>(new std::wstring(L"File 2 of 3 | 4.87 GB / 7.59 GB\r\n64% | Elapsed 02:23 | 34.17 MB/s | ETA 01:19")));
    SendMessageW(window,WMU_SET_FILE_PROGRESS,0,reinterpret_cast<LPARAM>(new ProgressPayload{64,100}));
    SendMessageW(window,WMU_SET_PROGRESS,0,reinterpret_cast<LPARAM>(new ProgressPayload{52,100}));
    Require(state->overall == 52 && state->filePercent == 64,"Progress values mixed");
    render("active.bmp");
    std::vector<UploadEntry> retry;
    state->retry = &retry;
    auto pump = [&](auto done) {
        MSG msg{};
        while (!done() && GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            if (!IsDialogMessageW(window, &msg))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    };
    if (live)
    {
        SetWindowTextW(window,L"UploadToS3 UI smoke test");
        SetWindowPos(window,nullptr,100,100,0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_SHOWWINDOW);
        SetFocus(state->buttonCancel);
        pump([&] { return state->cancelRequested.load(); });
    }
    else SendMessageW(window, WM_COMMAND, MAKEWPARAM(kCancelButtonId, BN_CLICKED), 0);
    Require(state->cancelRequested.load() && WaitForSingleObject(state->cancelEvent, 0) == WAIT_OBJECT_0,
        "Cancel button did not signal cancellation");
    auto result = std::make_unique<BatchResult>();
    result->planned = 1;
    result->error = L"Simulated failure";
    result->pending.push_back({L"fixture.txt", L"parent/fixture.txt", L"https://example.invalid/fixture.txt"});
    SendMessageW(window, WMU_RESULT, 0, reinterpret_cast<LPARAM>(result.release()));
    Require((GetWindowLongPtrW(state->details,GWL_STYLE) & WS_VISIBLE) != 0, "Inline result missing");
    GetClientRect(window, &client);
    render("preview.bmp");
    if (GetEnvironmentVariableW(L"UPLOAD_TEST_RENDER",nullptr,0))
    {
        // Preview success without writing to the system clipboard or touching retry data.
        state->current = L"Upload complete";
        state->status = L"Links copied to clipboard";
        state->result->error.clear();
        state->result->uploaded.push_back(state->result->pending.front());
        SetWindowTextW(state->details,L"Successful links\r\nhttps://example.invalid/fixture.txt");
        ShowWindow(state->retryButton,SW_HIDE);
        ShowWindow(state->buttonCopyLinks,SW_SHOW);
        EnableWindow(state->buttonCopyLinks,TRUE);
        render("success.bmp");
        ShowWindow(state->retryButton,SW_SHOW);
    }
    if (live)
    {
        SetWindowTextW(window,L"UploadToS3 UI smoke test");
        pump([&] { return !IsWindow(window); });
    }
    else SendMessageW(state->retryButton, BM_CLICK, 0, 0);
    Require(!IsWindow(window) && retry.size() == 1 && retry[0].objectKey == L"parent/fixture.txt", "Retry lost the original folder");
    MSG message{};
    while (PeekMessageW(&message, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {}
}

int TestPrivateClipboard()
{
    HWINSTA originalStation = GetProcessWindowStation();
    HDESK originalDesktop = GetThreadDesktop(GetCurrentThreadId());
    HWINSTA station = CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS, nullptr);
    if (station == nullptr || !SetProcessWindowStation(station)) return 77;
    HDESK desktop = CreateDesktopW(L"UploadToS3OfflineTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (desktop == nullptr || !SetThreadDesktop(desktop)) return 77;
    HWND owner = CreateWindowExW(0, L"STATIC", L"Private clipboard test", 0, 0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
    Require(owner != nullptr, "Private clipboard window creation failed");
    Require(CopyToClipboard(owner, L"https://example.invalid/\u00e9"), "Clipboard copy failed with a real owner");
    Require(OpenClipboard(owner), "Private clipboard could not be read");
    HGLOBAL data = GetClipboardData(CF_UNICODETEXT);
    const wchar_t* text = static_cast<const wchar_t*>(GlobalLock(data));
    const bool matches = text != nullptr && std::wstring(text) == L"https://example.invalid/\u00e9";
    GlobalUnlock(data);
    CloseClipboard();
    Require(matches, "Clipboard contents do not match copied links");

    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool locked = false;
    std::thread holder([&]()
    {
        SetThreadDesktop(desktop);
        HWND otherOwner = CreateWindowExW(0, L"STATIC", L"Clipboard holder", 0, 0, 0, 1, 1,
            nullptr, nullptr, nullptr, nullptr);
        locked = otherOwner != nullptr && OpenClipboard(otherOwner) != FALSE;
        SetEvent(ready);
        WaitForSingleObject(release, 5000);
        if (locked) CloseClipboard();
        DestroyWindow(otherOwner);
    });
    WaitForSingleObject(ready, 5000);
    const bool failedWhileBusy = !CopyToClipboard(owner, L"must not claim success");
    SetEvent(release);
    holder.join();
    CloseHandle(ready);
    CloseHandle(release);
    Require(locked && failedWhileBusy, "Clipboard contention was reported as success");
    Require(CopyToClipboard(owner, L"retry succeeded"), "Clipboard retry did not recover");
    DestroyWindow(owner);
    SetThreadDesktop(originalDesktop);
    SetProcessWindowStation(originalStation);
    CloseDesktop(desktop);
    CloseWindowStation(station);
    return 0;
}
}

int wmain(int argc, wchar_t* argv[])
{
    try
    {
        if (argc > 1)
        {
            const std::wstring mode(argv[1]);
            if (mode == L"--ui-smoke") { TestWindowLayout(true); return 0; }
            if (mode == L"--live-fixtures" && argc==6) return LiveFixtures(argv[2],argv[3],argv[4],std::wstring(argv[5])==L"batch");
            if (mode == L"--mock-child") return FakeChild(argv[2]);
            if (mode == L"--credentials-file") return FakeUpload(argc, argv);
            if (mode == L"--clipboard-child") return TestPrivateClipboard();
            if (mode == L"--com-idle-child")
            {
                const CLSID testClass = { 0x18221b76, 0x452e, 0x4fa1, { 0x8e, 0x48, 0xcb, 0xab, 0x2e, 0xd6, 0x29, 0x6d } };
                return RunComServer(testClass, 200);
            }
        }
        const std::pair<const char*, void(*)()> tests[] =
        {
            { "Windows PowerShell signature and Appx module isolation", TestInstallerModules },
            { "v2 progress, options and embedded package", TestV2 },
            { "progress parsing and transfer/finalization watchdog", TestProgressAndWatchdog },
            { "URL encoding and recursive upload plans", TestUrlsAndPlans },
            { "cancellation during folder scans", TestScanCancellation },
            { "owned versus user manifest cleanup", TestManifests },
            { "real child-process timeout, cancellation and bounded diagnostics", TestProcessRunner },
            { "partial batch results, literal paths and configurable tuning", TestBatchResults },
            { "COM object counts and actual idle exit", TestComLifetime },
            { "actual MakeAppx sparse-package creation and read-back", TestSparsePackagePacking },
            { "hidden dark-window controls and cancellation", [] { TestWindowLayout(false); } }
        };
        for (const auto& test : tests)
        {
            test.second();
            std::cout << "PASS: " << test.first << std::endl;
        }
        const auto clipboard = RunProcess(GetModulePath(), { L"--clipboard-child" }, GetBaseDirectory());
        Require(clipboard.exitCode == 0 || clipboard.exitCode == 77, "Private clipboard tests failed");
        std::cout << (clipboard.exitCode == 0 ? "PASS" : "SKIP (isolated window station unavailable)")
            << ": clipboard ownership, contention and retry (user clipboard untouched)" << std::endl;
        std::cout << "Offline tests completed. No S3 connections or package changes were made." << std::endl;
        return 0;
    }
    catch (const std::exception& exception)
    {
        std::cerr << "FAIL: " << exception.what() << std::endl;
        return 1;
    }
}
