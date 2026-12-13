// ZellaUpdater.cpp - Lightweight Dark-Gold Native Win32 Auto-Updater for ZellaTrix
// Zero external DLL dependencies (Win32 + WinINet + GDI only)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <wininet.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <thread>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>

#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")

static std::string ReadInstalledVersion() {
    HKEY hKey = nullptr;
    std::string ver;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\GrimeZ\\Metin2", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        char buf[64]{};
        DWORD sz = sizeof(buf) - 1;
        DWORD type = 0;
        if (RegQueryValueExA(hKey, "Version", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS && type == REG_SZ) {
            ver.assign(buf);
        }
        RegCloseKey(hKey);
    }
    return ver;
}

static void WriteInstalledVersion(const std::string& ver) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\GrimeZ\\Metin2", 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExA(hKey, "Version", 0, REG_SZ, reinterpret_cast<const BYTE*>(ver.c_str()), (DWORD)(ver.size() + 1));
        RegCloseKey(hKey);
    }
}

static bool GetFastFileSize(const std::wstring& path, uint64_t& outSize) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    LARGE_INTEGER li{};
    li.HighPart = fad.nFileSizeHigh;
    li.LowPart = fad.nFileSizeLow;
    outSize = static_cast<uint64_t>(li.QuadPart);
    return true;
}

static const char* PATCH_HOST     = "grimez.eu";
static const char* PATCH_BASE_URL = "https://grimez.eu/patch/";
static const char* MANIFEST_URL   = "https://grimez.eu/patch/manifest.json";

struct ManifestFile {
    std::string path;
    std::string crc32;
    uint64_t size = 0;
};

struct UiState {
    std::mutex mtx;
    std::wstring title = L"GRIMEZ METIN2 PATCHER";
    std::wstring subtitle = L"Checking for updates...";
    std::wstring detail = L"Connecting to patch server...";
    int percent = 0;
    bool finished = false;
    bool failed = false;
    std::wstring errorMsg;
};

static UiState g_ui;
static HWND g_hwnd = nullptr;
static DWORD g_parentPid = 0;
static std::wstring g_relaunchExe = L"metin2client.exe";
static std::wstring g_baseDir;
static bool g_isFreshInstall = false;

static void CreateDesktopShortcut(const std::wstring& targetExe, const std::wstring& workDir) {
    wchar_t deskPath[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, deskPath))) return;
    std::wstring lnkPath = std::wstring(deskPath) + L"\\GrimeZ Metin2.lnk";
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IShellLinkW* psl = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&psl))) {
        psl->SetPath(targetExe.c_str());
        psl->SetWorkingDirectory(workDir.c_str());
        psl->SetDescription(L"GrimeZ Metin2 - ZellaTrix");
        std::wstring icoPath = workDir + L"\\metin2.ico";
        if (GetFileAttributesW(icoPath.c_str()) != INVALID_FILE_ATTRIBUTES)
            psl->SetIconLocation(icoPath.c_str(), 0);
        IPersistFile* ppf = nullptr;
        if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile, (void**)&ppf))) {
            ppf->Save(lnkPath.c_str(), TRUE);
            ppf->Release();
        }
        psl->Release();
    }
    if (SUCCEEDED(hr)) CoUninitialize();
}

// Standard IEEE 802.3 CRC32
static uint32_t g_crcTable[256];
static void InitCrcTable() {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crcTable[i] = c;
    }
}

static bool ComputeFileCrc32AndSize(const std::wstring& path, uint32_t& outCrc, uint64_t& outSize) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(h, &li)) { CloseHandle(h); return false; }
    outSize = static_cast<uint64_t>(li.QuadPart);

    std::vector<uint8_t> buf(1024 * 1024);
    uint32_t crc = 0xFFFFFFFFu;
    DWORD readBytes = 0;
    while (ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &readBytes, nullptr) && readBytes > 0) {
        for (DWORD i = 0; i < readBytes; ++i)
            crc = g_crcTable[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    }
    CloseHandle(h);
    outCrc = crc ^ 0xFFFFFFFFu;
    return true;
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static void SetUi(const std::wstring& sub, const std::wstring& det, int pct) {
    {
        std::lock_guard<std::mutex> lk(g_ui.mtx);
        if (!sub.empty()) g_ui.subtitle = sub;
        if (!det.empty()) g_ui.detail = det;
        if (pct >= 0) g_ui.percent = (pct > 100) ? 100 : pct;
    }
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void EnsureParentDirs(const std::wstring& fullPath) {
    size_t pos = fullPath.find(L'\\');
    while (pos != std::wstring::npos) {
        std::wstring dir = fullPath.substr(0, pos);
        if (dir.size() > 2) CreateDirectoryW(dir.c_str(), nullptr);
        pos = fullPath.find(L'\\', pos + 1);
    }
}

static bool HttpDownloadToString(HINTERNET hInet, const std::string& url, std::string& out) {
    HINTERNET hUrl = InternetOpenUrlA(hInet, url.c_str(), nullptr, 0,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_PRAGMA_NOCACHE, 0);
    if (!hUrl) return false;
    DWORD statusCode = 0, statusLen = sizeof(statusCode);
    HttpQueryInfoA(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &statusCode, &statusLen, nullptr);
    if (statusCode != 200) { InternetCloseHandle(hUrl); return false; }

    out.clear();
    char buf[32768];
    DWORD n = 0;
    while (InternetReadFile(hUrl, buf, sizeof(buf), &n) && n > 0) {
        out.append(buf, n);
    }
    InternetCloseHandle(hUrl);
    return !out.empty();
}

static std::string UrlEncodePath(const std::string& p) {
    std::string out;
    for (unsigned char c : p) {
        if (c == '\\') out += '/';
        else if (c == ' ') out += "%20";
        else out += (char)c;
    }
    return out;
}

static bool HttpDownloadToFileKeepAlive(HINTERNET hConn, const std::string& objPath, const std::wstring& dstPart,
                                        std::atomic<uint64_t>& totalDownloaded, uint64_t totalToDownload,
                                        DWORD startTick, std::atomic<DWORD>& lastUiTick,
                                        const std::wstring& dispName) {
    DWORD flags = INTERNET_FLAG_SECURE | INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE |
                  INTERNET_FLAG_PRAGMA_NOCACHE | INTERNET_FLAG_KEEP_CONNECTION;
    HINTERNET hReq = HttpOpenRequestA(hConn, "GET", objPath.c_str(), "HTTP/1.1", nullptr, nullptr, flags, 0);
    if (!hReq) return false;
    if (!HttpSendRequestA(hReq, nullptr, 0, nullptr, 0)) {
        InternetCloseHandle(hReq);
        return false;
    }
    DWORD statusCode = 0, statusLen = sizeof(statusCode);
    HttpQueryInfoA(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &statusCode, &statusLen, nullptr);
    if (statusCode != 200) {
        InternetCloseHandle(hReq);
        return false;
    }

    EnsureParentDirs(dstPart);
    HANDLE hFile = CreateFileW(dstPart.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        InternetCloseHandle(hReq);
        return false;
    }

    std::vector<char> buf(512 * 1024); // 512 KB high-throughput buffer
    DWORD n = 0, written = 0;
    bool ok = true;
    uint64_t fileWritten = 0;
    while (InternetReadFile(hReq, buf.data(), (DWORD)buf.size(), &n) && n > 0) {
        if (!WriteFile(hFile, buf.data(), n, &written, nullptr) || written != n) {
            ok = false;
            break;
        }
        fileWritten += n;
        uint64_t curTotal = totalDownloaded.fetch_add(n, std::memory_order_relaxed) + n;
        DWORD now = GetTickCount();
        DWORD prev = lastUiTick.load(std::memory_order_relaxed);
        if (now - prev >= 80 && lastUiTick.compare_exchange_weak(prev, now, std::memory_order_relaxed)) {
            int pct = totalToDownload > 0 ? (int)((curTotal * 100ULL) / totalToDownload) : 100;
            double secs = (now > startTick) ? ((now - startTick) / 1000.0) : 0.1;
            double mbps = (curTotal / (1024.0 * 1024.0)) / secs;
            wchar_t det[256];
            swprintf_s(det, L"%.1f / %.1f MB  (%.1f MB/s)  -  %ls",
                       curTotal / (1024.0 * 1024.0),
                       totalToDownload / (1024.0 * 1024.0),
                       mbps, dispName.c_str());
            SetUi(L"", det, pct);
        }
    }
    if (!ok) {
        totalDownloaded.fetch_sub(fileWritten, std::memory_order_relaxed);
    }
    CloseHandle(hFile);
    InternetCloseHandle(hReq);
    return ok;
}

// Minimal JSON helpers for manifest.json
static std::string ExtractJsonString(const std::string& json, size_t start, const std::string& key, size_t endLimit = std::string::npos) {
    std::string needle = "\"" + key + "\"";
    size_t k = json.find(needle, start);
    if (k == std::string::npos || (endLimit != std::string::npos && k > endLimit)) return "";
    size_t colon = json.find(':', k + needle.size());
    if (colon == std::string::npos) return "";
    size_t q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos || (endLimit != std::string::npos && q1 > endLimit)) return "";
    size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    return json.substr(q1 + 1, q2 - q1 - 1);
}

static uint64_t ExtractJsonUint(const std::string& json, size_t start, const std::string& key, size_t endLimit = std::string::npos) {
    std::string needle = "\"" + key + "\"";
    size_t k = json.find(needle, start);
    if (k == std::string::npos || (endLimit != std::string::npos && k > endLimit)) return 0;
    size_t colon = json.find(':', k + needle.size());
    if (colon == std::string::npos) return 0;
    size_t p = colon + 1;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
    uint64_t val = 0;
    while (p < json.size() && json[p] >= '0' && json[p] <= '9') {
        val = val * 10 + (uint64_t)(json[p] - '0');
        ++p;
    }
    return val;
}

static bool ParseManifest(const std::string& json, std::string& outVersion, std::string& outPrevVersion,
                          std::set<std::string>& outChanged, std::vector<ManifestFile>& outFiles) {
    outVersion = ExtractJsonString(json, 0, "version", 512);
    if (outVersion.empty()) return false;
    outPrevVersion = ExtractJsonString(json, 0, "prev_version", 512);

    outChanged.clear();
    size_t cpos = json.find("\"changed\"");
    if (cpos != std::string::npos) {
        size_t ca = json.find('[', cpos);
        size_t ce = (ca != std::string::npos) ? json.find(']', ca) : std::string::npos;
        if (ca != std::string::npos && ce != std::string::npos) {
            size_t p = ca + 1;
            while (p < ce) {
                size_t q1 = json.find('"', p);
                if (q1 == std::string::npos || q1 >= ce) break;
                size_t q2 = json.find('"', q1 + 1);
                if (q2 == std::string::npos || q2 >= ce) break;
                outChanged.insert(json.substr(q1 + 1, q2 - q1 - 1));
                p = q2 + 1;
            }
        }
    }

    size_t fpos = json.find("\"files\"");
    if (fpos == std::string::npos) return false;
    size_t arr = json.find('[', fpos);
    if (arr == std::string::npos) return false;

    size_t pos = arr;
    while (true) {
        size_t ob = json.find('{', pos);
        if (ob == std::string::npos) break;
        size_t cb = json.find('}', ob);
        if (cb == std::string::npos) break;
        ManifestFile mf;
        mf.path  = ExtractJsonString(json, ob, "path", cb);
        mf.crc32 = ExtractJsonString(json, ob, "crc32", cb);
        mf.size  = ExtractJsonUint(json, ob, "size", cb);
        if (!mf.path.empty() && !mf.crc32.empty()) {
            outFiles.push_back(mf);
        }
        pos = cb + 1;
    }
    return !outFiles.empty();
}

static void LaunchGameAndExit() {
    std::wstring cmd = L"\"" + g_relaunchExe + L"\" --updated";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    if (CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, 0, nullptr, g_baseDir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
}

static void WorkerThread() {
    InitCrcTable();

    // Wait for parent metin2client.exe to exit so packs & exe are unlocked
    if (g_parentPid != 0) {
        SetUi(L"Preparing update...", L"Waiting for game client to close...", 2);
        HANDLE hParent = OpenProcess(SYNCHRONIZE, FALSE, g_parentPid);
        if (hParent) {
            WaitForSingleObject(hParent, 8000);
            CloseHandle(hParent);
        }
        Sleep(250);
    }

    HINTERNET hInet = InternetOpenA("GrimeZUpdater/1.0", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!hInet) {
        SetUi(L"Connection failed", L"Could not initialize network.", 0);
        Sleep(1500);
        LaunchGameAndExit();
        return;
    }
    DWORD connTimeout = 20000;
    DWORD recvTimeout = 60000;
    DWORD maxConns = 16;
    InternetSetOptionA(hInet, INTERNET_OPTION_CONNECT_TIMEOUT, &connTimeout, sizeof(connTimeout));
    InternetSetOptionA(hInet, INTERNET_OPTION_RECEIVE_TIMEOUT, &recvTimeout, sizeof(recvTimeout));
    InternetSetOptionA(nullptr, INTERNET_OPTION_MAX_CONNS_PER_SERVER, &maxConns, sizeof(maxConns));
    InternetSetOptionA(nullptr, INTERNET_OPTION_MAX_CONNS_PER_1_0_SERVER, &maxConns, sizeof(maxConns));

    SetUi(L"Checking version...", L"Downloading patch manifest...", 5);
    std::string manifestJson;
    if (!HttpDownloadToString(hInet, MANIFEST_URL, manifestJson)) {
        InternetCloseHandle(hInet);
        SetUi(L"Patch server unreachable", L"Launching game...", 0);
        Sleep(1200);
        LaunchGameAndExit();
        return;
    }

    std::string remoteVer, prevVer;
    std::set<std::string> changedSet;
    std::vector<ManifestFile> files;
    if (!ParseManifest(manifestJson, remoteVer, prevVer, changedSet, files)) {
        InternetCloseHandle(hInet);
        SetUi(L"Invalid manifest", L"Launching game...", 0);
        Sleep(1200);
        LaunchGameAndExit();
        return;
    }

    // Remove legacy loose patch_version.txt if present
    DeleteFileW((g_baseDir + L"\\patch_version.txt").c_str());

    std::string localVer = ReadInstalledVersion();
    std::wstring verW = Utf8ToWide(remoteVer);

    // Fast path 1: Already on latest version -> zero disk scan, instant launch!
    if (!g_isFreshInstall && !localVer.empty() && localVer == remoteVer) {
        InternetCloseHandle(hInet);
        SetUi(L"Up to date! (v" + verW + L")", L"Launching Metin2...", 100);
        Sleep(150);
        LaunchGameAndExit();
        return;
    }

    // Fast path 2: Incremental delta update -> only check/download files in manifest["changed"]!
    bool deltaOnly = (!g_isFreshInstall && !prevVer.empty() && localVer == prevVer && !changedSet.empty());
    SetUi(L"Updating to v" + verW + L"...", deltaOnly ? L"Checking updated files..." : L"Verifying game files...", 10);

    std::vector<ManifestFile> toDownload;
    uint64_t totalBytesToDownload = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& mf = files[i];
        std::string low = mf.path;
        for (char& c : low) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!g_isFreshInstall && (low == "grimezupdater.exe" || low == "zellaupdater.exe")) continue;

        if (deltaOnly && changedSet.find(mf.path) == changedSet.end()) continue;

        std::wstring relW = Utf8ToWide(mf.path);
        for (wchar_t& wc : relW) if (wc == L'/') wc = L'\\';
        std::wstring localPath = g_baseDir + L"\\" + relW;

        bool need = true;
        uint64_t fastSize = 0;
        if (GetFastFileSize(localPath, fastSize) && fastSize == mf.size) {
            // Skip multi-GB CRC32 read on giant unchanged packs (>5 MB) unless explicitly in delta changed list
            if (!deltaOnly && mf.size > 5ULL * 1024ULL * 1024ULL) {
                need = false;
            } else {
                uint32_t localCrc = 0;
                uint64_t localSize = 0;
                if (ComputeFileCrc32AndSize(localPath, localCrc, localSize) && localSize == mf.size) {
                    char hex[16];
                    sprintf_s(hex, "%08x", localCrc);
                    std::string rcrc = mf.crc32;
                    for (char& c : rcrc) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                    if (rcrc == hex) need = false;
                }
            }
        }
        if (need) {
            toDownload.push_back(mf);
            totalBytesToDownload += mf.size;
        }
        if (deltaOnly) {
            SetUi(L"", L"Checking: " + Utf8ToWide(mf.path), 15);
        } else if ((i & 7) == 0) {
            int checkPct = 10 + (int)((i + 1) * 15 / files.size());
            SetUi(L"", L"Checking: " + Utf8ToWide(mf.path), checkPct);
        }
    }

    if (!toDownload.empty()) {
        // Largest files first so all parallel workers stay saturated with zero tail lag
        std::sort(toDownload.begin(), toDownload.end(),
                  [](const ManifestFile& a, const ManifestFile& b) { return a.size > b.size; });

        std::atomic<size_t> nextIdx{0};
        std::atomic<size_t> doneFiles{0};
        std::atomic<uint64_t> doneBytes{0};
        std::atomic<bool> anyFailed{false};
        std::atomic<DWORD> lastUiTick{GetTickCount()};
        DWORD startTick = GetTickCount();
        std::mutex errMtx;
        std::wstring failedFile;

        size_t numThreads = (toDownload.size() < 6) ? toDownload.size() : 6;
        std::vector<std::thread> pool;
        pool.reserve(numThreads);

        auto workerFn = [&]() {
            HINTERNET hConn = InternetConnectA(hInet, PATCH_HOST, INTERNET_DEFAULT_HTTPS_PORT,
                                               nullptr, nullptr, INTERNET_SERVICE_HTTP, 0, 0);
            if (!hConn) {
                anyFailed.store(true);
                return;
            }
            while (!anyFailed.load(std::memory_order_relaxed)) {
                size_t idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= toDownload.size()) break;

                const auto& mf = toDownload[idx];
                std::wstring relW = Utf8ToWide(mf.path);
                for (wchar_t& wc : relW) if (wc == L'/') wc = L'\\';
                std::wstring localPath = g_baseDir + L"\\" + relW;
                std::wstring partPath  = localPath + L".part";
                std::wstring dispName  = Utf8ToWide(mf.path);
                std::string objPath    = "/patch/files/" + UrlEncodePath(mf.path) + "?v=" + mf.crc32;

                bool ok = false;
                for (int attempt = 0; attempt < 3 && !ok && !anyFailed.load(std::memory_order_relaxed); ++attempt) {
                    if (attempt > 0) {
                        // Re-establish connection on retry
                        InternetCloseHandle(hConn);
                        Sleep(600);
                        hConn = InternetConnectA(hInet, PATCH_HOST, INTERNET_DEFAULT_HTTPS_PORT,
                                                 nullptr, nullptr, INTERNET_SERVICE_HTTP, 0, 0);
                        if (!hConn) break;
                    }
                    ok = HttpDownloadToFileKeepAlive(hConn, objPath, partPath, doneBytes, totalBytesToDownload,
                                                     startTick, lastUiTick, dispName);
                    if (!ok) DeleteFileW(partPath.c_str());
                }

                if (!ok) {
                    DeleteFileW(partPath.c_str());
                    {
                        std::lock_guard<std::mutex> lk(errMtx);
                        if (failedFile.empty()) failedFile = dispName;
                    }
                    anyFailed.store(true);
                    break;
                }

                // Replace target atomically (retry briefly if antivirus holds lock)
                bool moved = false;
                for (int tries = 0; tries < 10; ++tries) {
                    if (MoveFileExW(partPath.c_str(), localPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                        moved = true;
                        break;
                    }
                    Sleep(200);
                }
                if (!moved) DeleteFileW(partPath.c_str());

                size_t finishedCount = doneFiles.fetch_add(1, std::memory_order_relaxed) + 1;
                wchar_t sub[128];
                swprintf_s(sub, L"Updating to v%ls...", verW.c_str());
                int pct = totalBytesToDownload > 0 ? (int)((doneBytes.load() * 100ULL) / totalBytesToDownload) : 100;
                SetUi(sub, L"", pct);
            }
            if (hConn) InternetCloseHandle(hConn);
        };

        wchar_t initSub[128];
        swprintf_s(initSub, L"Updating to v%ls...", verW.c_str());
        SetUi(initSub, L"Downloading game files...", 0);

        for (size_t t = 0; t < numThreads; ++t) pool.emplace_back(workerFn);
        for (auto& th : pool) if (th.joinable()) th.join();

        if (anyFailed.load()) {
            InternetCloseHandle(hInet);
            MessageBoxW(g_hwnd, (L"Failed to download: " + failedFile + L"\nLaunching existing client.").c_str(),
                        L"GrimeZ Metin2 Patcher", MB_ICONWARNING);
            LaunchGameAndExit();
            return;
        }
    }

    InternetCloseHandle(hInet);

    // Save installed version in Windows Registry (no loose patch_version.txt on disk)
    WriteInstalledVersion(remoteVer);
    DeleteFileW((g_baseDir + L"\\patch_version.txt").c_str());

    if (g_isFreshInstall) {
        CreateDesktopShortcut(g_relaunchExe, g_baseDir);
    }

    SetUi(L"Update complete! (v" + verW + L")", L"Launching Metin2...", 100);
    Sleep(450);
    LaunchGameAndExit();
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);

        // Double buffer
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);

        // Background #0E131A
        HBRUSH bg = CreateSolidBrush(RGB(14, 19, 26));
        FillRect(mem, &rc, bg);
        DeleteObject(bg);

        // Outer gold/steel border #3C5068
        HPEN pen = CreatePen(PS_SOLID, 2, RGB(180, 145, 78));
        HGDIOBJ oldPen = SelectObject(mem, pen);
        HGDIOBJ oldBr = SelectObject(mem, GetStockObject(NULL_BRUSH));
        Rectangle(mem, 1, 1, rc.right - 1, rc.bottom - 1);
        SelectObject(mem, oldBr);
        SelectObject(mem, oldPen);
        DeleteObject(pen);

        // Header bar #141C28
        RECT hdr = {2, 2, rc.right - 2, 46};
        HBRUSH hbr = CreateSolidBrush(RGB(20, 28, 40));
        FillRect(mem, &hdr, hbr);
        DeleteObject(hbr);

        // Gold accent line under header
        RECT line = {2, 46, rc.right - 2, 48};
        HBRUSH gbr = CreateSolidBrush(RGB(212, 168, 86));
        FillRect(mem, &line, gbr);
        DeleteObject(gbr);

        std::wstring title, sub, det;
        int pct = 0;
        {
            std::lock_guard<std::mutex> lk(g_ui.mtx);
            title = g_ui.title;
            sub   = g_ui.subtitle;
            det   = g_ui.detail;
            pct   = g_ui.percent;
        }

        SetBkMode(mem, TRANSPARENT);

        HFONT fTitle = CreateFontW(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HFONT fSub   = CreateFontW(16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HFONT fDet   = CreateFontW(14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

        SelectObject(mem, fTitle);
        SetTextColor(mem, RGB(255, 213, 139));
        RECT rTitle = {18, 12, rc.right - 18, 40};
        DrawTextW(mem, title.c_str(), -1, &rTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        SelectObject(mem, fSub);
        SetTextColor(mem, RGB(230, 236, 245));
        RECT rSub = {20, 62, rc.right - 20, 86};
        DrawTextW(mem, sub.c_str(), -1, &rSub, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        // Progress bar track
        RECT track = {20, 96, rc.right - 20, 120};
        HBRUSH tbr = CreateSolidBrush(RGB(26, 35, 48));
        FillRect(mem, &track, tbr);
        DeleteObject(tbr);

        // Progress bar fill (gold -> green at 100%)
        int fillW = (int)((track.right - track.left - 4) * pct / 100);
        if (fillW > 0) {
            RECT fill = {track.left + 2, track.top + 2, track.left + 2 + fillW, track.bottom - 2};
            HBRUSH fbr = CreateSolidBrush(pct >= 100 ? RGB(61, 214, 108) : RGB(218, 168, 72));
            FillRect(mem, &fill, fbr);
            DeleteObject(fbr);
        }

        // Track border
        HPEN tpen = CreatePen(PS_SOLID, 1, RGB(65, 92, 120));
        SelectObject(mem, tpen);
        SelectObject(mem, GetStockObject(NULL_BRUSH));
        Rectangle(mem, track.left, track.top, track.right, track.bottom);
        DeleteObject(tpen);

        // Percent text inside progress bar
        wchar_t pctBuf[16];
        swprintf_s(pctBuf, L"%d%%", pct);
        SelectObject(mem, fDet);
        SetTextColor(mem, RGB(255, 255, 255));
        DrawTextW(mem, pctBuf, -1, &track, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        // Detail line
        SetTextColor(mem, RGB(165, 178, 196));
        RECT rDet = {20, 132, rc.right - 20, 156};
        DrawTextW(mem, det.c_str(), -1, &rDet, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        DeleteObject(fTitle);
        DeleteObject(fSub);
        DeleteObject(fDet);

        BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_NCHITTEST) {
        LRESULT hit = DefWindowProcW(hwnd, msg, wp, lp);
        if (hit == HTCLIENT) return HTCAPTION; // allow dragging
        return hit;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    // Base dir = folder containing launcher; if standalone (no pack/Index & no metin2client.exe),
    // install cleanly into .\GrimeZ_Metin2\ subfolder so we never clutter Downloads/Desktop!
    wchar_t modPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, modPath, MAX_PATH);
    g_baseDir = modPath;
    size_t sl = g_baseDir.find_last_of(L"\\/");
    if (sl != std::wstring::npos) g_baseDir = g_baseDir.substr(0, sl);

    bool hasPack = GetFileAttributesW((g_baseDir + L"\\pack\\Index").c_str()) != INVALID_FILE_ATTRIBUTES;
    bool hasClient = GetFileAttributesW((g_baseDir + L"\\metin2client.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!hasPack && !hasClient) {
        g_isFreshInstall = true;
        g_baseDir = g_baseDir + L"\\GrimeZ_Metin2";
        CreateDirectoryW(g_baseDir.c_str(), nullptr);
    }
    g_relaunchExe = g_baseDir + L"\\metin2client.exe";

    // Parse args: --pid <N> --relaunch <path>
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--pid") == 0 && i + 1 < argc) {
            g_parentPid = (DWORD)_wtoi(argv[++i]);
        } else if (wcscmp(argv[i], L"--relaunch") == 0 && i + 1 < argc) {
            g_relaunchExe = argv[++i];
        }
    }
    if (argv) LocalFree(argv);

    HICON hIconBig   = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR);
    HICON hIconSmall = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = hIconBig;
    wc.hIconSm = hIconSmall;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GrimeZUpdaterWnd";
    RegisterClassExW(&wc);

    int W = 480, H = 172;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    g_hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"GrimeZ Metin2 Patcher",
                             WS_POPUP | WS_VISIBLE, sx, sy, W, H, nullptr, nullptr, hInst, nullptr);
    if (hIconBig)   SendMessageW(g_hwnd, WM_SETICON, ICON_BIG,   (LPARAM)hIconBig);
    if (hIconSmall) SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIconSmall);

    std::thread worker(WorkerThread);
    worker.detach();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
