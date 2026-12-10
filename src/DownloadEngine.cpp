#include "DownloadEngine.h"

static std::wstring GetAppDirectory() {
    wchar_t exePath[MAX_PATH] = { 0 };
    GetModuleFileNameW(NULL, exePath, MAX_PATH);
    PathRemoveFileSpecW(exePath);
    return exePath;
}

static void SetWinHttpTlsCompat(HINTERNET hSession) {
    if (!hSession) return;
    DWORD tls12_13 = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls12_13, sizeof(tls12_13))) {
        DWORD tls12 = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls12, sizeof(tls12));
    }
}

static void ConfigureWinHttpSession(HINTERNET hSession, DWORD redirectPolicy, DWORD maxConnsPerServer = 64) {
    if (!hSession) return;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));
    WinHttpSetOption(hSession, WINHTTP_OPTION_MAX_CONNS_PER_SERVER, &maxConnsPerServer, sizeof(maxConnsPerServer));
    WinHttpSetOption(hSession, WINHTTP_OPTION_MAX_CONNS_PER_1_0_SERVER, &maxConnsPerServer, sizeof(maxConnsPerServer));
    SetWinHttpTlsCompat(hSession);
    WinHttpSetTimeouts(hSession, 10000, 15000, 30000, 30000);
}

static void ConfigureWinHttpRequest(HINTERNET hRequest, DWORD secFlags, DWORD redirectPolicy, bool allowHttp2 = false) {
    if (!hRequest) return;
    if (allowHttp2) {
        DWORD http2Flag = WINHTTP_PROTOCOL_FLAG_HTTP2;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &http2Flag, sizeof(http2Flag));
    }
    DWORD readBufSize = 1024 * 1024; // 1 MB WinHTTP socket buffer keeps TCP receive window open at full line rate
    WinHttpSetOption(hRequest, WINHTTP_OPTION_READ_BUFFER_SIZE, &readBufSize, sizeof(readBufSize));
    WinHttpSetOption(hRequest, WINHTTP_OPTION_SECURITY_FLAGS, &secFlags, sizeof(secFlags));
    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));
}

class SpeedTracker {
public:
    explicit SpeedTracker(uint64_t initialBytes = 0) {
        Reset(initialBytes);
    }

    void Reset(uint64_t initialBytes = 0) {
        m_samples.clear();
        m_smoothedBps = 0.0;
        m_samples.emplace_back(std::chrono::steady_clock::now(), initialBytes);
    }

    double Update(uint64_t totalDownloadedBytes) {
        auto now = std::chrono::steady_clock::now();
        m_samples.emplace_back(now, totalDownloadedBytes);

        // Maintain a trailing 2.5s sliding window so transient burst/seek jitter doesn't swing UI speed
        while (m_samples.size() > 2) {
            auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_samples.front().first).count();
            if (ageMs > 2500) {
                m_samples.pop_front();
            } else {
                break;
            }
        }

        double windowSec = std::chrono::duration<double>(now - m_samples.front().first).count();
        if (windowSec >= 0.4 && m_samples.back().second >= m_samples.front().second) {
            double windowBps = (double)(m_samples.back().second - m_samples.front().second) / windowSec;
            m_smoothedBps = (m_smoothedBps <= 1.0) ? windowBps : (m_smoothedBps * 0.65 + windowBps * 0.35);
        }
        return m_smoothedBps;
    }

private:
    std::deque<std::pair<std::chrono::steady_clock::time_point, uint64_t>> m_samples;
    double m_smoothedBps = 0.0;
};

static bool DownloadComponentFile(const std::wstring& url, const std::wstring& destPath) {
    HINTERNET hSession = WinHttpOpen(L"TafimIDM/2.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    DWORD redirectAlways = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirectAlways, sizeof(redirectAlways));
    SetWinHttpTlsCompat(hSession);
    WinHttpSetTimeouts(hSession, 15000, 30000, 60000, 120000);

    URL_COMPONENTS uc = { 0 };
    uc.dwStructSize = sizeof(uc);
    std::vector<wchar_t> hostBuf(512, 0);
    std::vector<wchar_t> pathBuf(4096, 0);
    uc.lpszHostName = hostBuf.data();
    uc.dwHostNameLength = (DWORD)hostBuf.size();
    uc.lpszUrlPath = pathBuf.data();
    uc.dwUrlPathLength = (DWORD)pathBuf.size();
    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.length(), 0, &uc)) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hConnect = WinHttpConnect(hSession, hostBuf.data(), uc.nPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", pathBuf.data(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectAlways, sizeof(redirectAlways));
    bool ok = false;
    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, NULL)) {
        DWORD status = 0, stSz = sizeof(status);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &stSz, WINHTTP_NO_HEADER_INDEX);
        if (status == 200) {
            std::wstring tmpPath = destPath + L".tmp";
            HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hFile != INVALID_HANDLE_VALUE) {
                std::vector<char> buf(128 * 1024);
                DWORD readBytes = 0;
                uint64_t totalWritten = 0;
                while (WinHttpReadData(hRequest, buf.data(), (DWORD)buf.size(), &readBytes) && readBytes > 0) {
                    DWORD written = 0;
                    WriteFile(hFile, buf.data(), readBytes, &written, NULL);
                    totalWritten += written;
                }
                CloseHandle(hFile);
                if (totalWritten > 100 * 1024) {
                    ok = (MoveFileExW(tmpPath.c_str(), destPath.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE);
                }
                if (!ok) DeleteFileW(tmpPath.c_str());
            }
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

static bool FindFileRecursiveByName(const std::wstring& rootDir, const std::wstring& targetName, std::wstring& outPath) {
    WIN32_FIND_DATAW ffd;
    std::wstring search = rootDir + L"\\*";
    HANDLE hFind = FindFirstFileW(search.c_str(), &ffd);
    if (hFind == INVALID_HANDLE_VALUE) return false;
    do {
        if (wcscmp(ffd.cFileName, L".") == 0 || wcscmp(ffd.cFileName, L"..") == 0) continue;
        std::wstring full = rootDir + L"\\" + ffd.cFileName;
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (FindFileRecursiveByName(full, targetName, outPath)) {
                FindClose(hFind);
                return true;
            }
        } else if (_wcsicmp(ffd.cFileName, targetName.c_str()) == 0) {
            outPath = full;
            FindClose(hFind);
            return true;
        }
    } while (FindNextFileW(hFind, &ffd));
    FindClose(hFind);
    return false;
}

static void DeleteDirectoryRecursive(const std::wstring& dir) {
    WIN32_FIND_DATAW ffd;
    HANDLE hFind = FindFirstFileW((dir + L"\\*").c_str(), &ffd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(ffd.cFileName, L".") == 0 || wcscmp(ffd.cFileName, L"..") == 0) continue;
            std::wstring full = dir + L"\\" + ffd.cFileName;
            if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                DeleteDirectoryRecursive(full);
            } else {
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(hFind, &ffd));
        FindClose(hFind);
    }
    RemoveDirectoryW(dir.c_str());
}

static std::wstring LocateFfmpegIfExists() {
    // 1. Current application directory
    wchar_t localFfmpeg[MAX_PATH];
    PathCombineW(localFfmpeg, GetAppDirectory().c_str(), L"ffmpeg.exe");
    if (GetFileAttributesW(localFfmpeg) != INVALID_FILE_ATTRIBUTES) {
        return localFfmpeg;
    }

    // 2. SearchPathW in system PATH
    wchar_t pathBuf[MAX_PATH] = { 0 };
    if (SearchPathW(NULL, L"ffmpeg.exe", NULL, MAX_PATH, pathBuf, NULL) > 0) {
        return pathBuf;
    }

    // 3. WinGet package directory (exact + wildcard fallback for version updates)
    wchar_t localAppData[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, localAppData))) {
        std::wstring wingetBase = std::wstring(localAppData) + L"\\Microsoft\\WinGet\\Packages";
        std::wstring wingetFfmpeg = wingetBase + L"\\Gyan.FFmpeg_Microsoft.Winget.Source_8wekyb3d8bbwe\\ffmpeg-9.0.2-full_build\\bin\\ffmpeg.exe";
        if (GetFileAttributesW(wingetFfmpeg.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return wingetFfmpeg;
        }
        WIN32_FIND_DATAW pkgFfd;
        HANDLE hPkg = FindFirstFileW((wingetBase + L"\\Gyan.FFmpeg*").c_str(), &pkgFfd);
        if (hPkg != INVALID_HANDLE_VALUE) {
            do {
                if (pkgFfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    std::wstring pkgDir = wingetBase + L"\\" + pkgFfd.cFileName;
                    WIN32_FIND_DATAW subFfd;
                    HANDLE hSub = FindFirstFileW((pkgDir + L"\\ffmpeg*").c_str(), &subFfd);
                    if (hSub != INVALID_HANDLE_VALUE) {
                        do {
                            if (subFfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                                std::wstring cand = pkgDir + L"\\" + subFfd.cFileName + L"\\bin\\ffmpeg.exe";
                                if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                                    FindClose(hSub);
                                    FindClose(hPkg);
                                    return cand;
                                }
                            }
                        } while (FindNextFileW(hSub, &subFfd));
                        FindClose(hSub);
                    }
                }
            } while (FindNextFileW(hPkg, &pkgFfd));
            FindClose(hPkg);
        }
    }

    return L"";
}

static std::mutex g_toolBootstrapMutex;

static std::wstring LocateFfmpeg() {
    std::wstring found = LocateFfmpegIfExists();
    if (!found.empty()) return found;

    std::lock_guard<std::mutex> lock(g_toolBootstrapMutex);
    found = LocateFfmpegIfExists();
    if (!found.empty()) return found;

    std::wstring appDir = GetAppDirectory();
    std::wstring targetFfmpeg = appDir + L"\\ffmpeg.exe";
    std::wstring targetFfprobe = appDir + L"\\ffprobe.exe";

    wchar_t tempDir[MAX_PATH] = { 0 };
    if (GetTempPathW(MAX_PATH, tempDir) > 0) {
        std::wstring zipPath = std::wstring(tempDir) + L"tafim_ffmpeg.zip";
        std::wstring extDir = std::wstring(tempDir) + L"tafim_ffmpeg_ext";
        DeleteDirectoryRecursive(extDir);
        SHCreateDirectoryExW(NULL, extDir.c_str(), NULL);

        if (DownloadComponentFile(L"https://www.gyan.dev/ffmpeg/builds/ffmpeg-release-essentials.zip", zipPath)) {
            std::wstring tarCmd = L"tar.exe -xf \"" + zipPath + L"\" -C \"" + extDir + L"\"";
            STARTUPINFOW si = { sizeof(si) };
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi = { 0 };
            std::vector<wchar_t> cmdBuf(tarCmd.begin(), tarCmd.end());
            cmdBuf.push_back(0);
            if (CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 120000);
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
            }

            std::wstring foundExe, foundProbe;
            if (FindFileRecursiveByName(extDir, L"ffmpeg.exe", foundExe)) {
                MoveFileExW(foundExe.c_str(), targetFfmpeg.c_str(), MOVEFILE_REPLACE_EXISTING);
            }
            if (FindFileRecursiveByName(extDir, L"ffprobe.exe", foundProbe)) {
                MoveFileExW(foundProbe.c_str(), targetFfprobe.c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        }
        DeleteFileW(zipPath.c_str());
        DeleteDirectoryRecursive(extDir);
    }

    if (GetFileAttributesW(targetFfmpeg.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return targetFfmpeg;
    }
    return L"ffmpeg.exe";
}

static bool MergeDashStreams(const std::wstring& videoPath, const std::wstring& audioPath, const std::wstring& outputPath, bool allowVideoOnlyFallback = true) {
    std::wstring ffmpeg = LocateFfmpeg();

    auto runMergeCmd = [&](const std::wstring& cmd, DWORD waitMs) -> bool {
        STARTUPINFOW si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = { 0 };
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(0);
        if (!CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            return false;
        }
        WaitForSingleObject(pi.hProcess, waitMs);
        DWORD exitCode = 1;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        if (exitCode != 0) return false;

        HANDLE hFile = CreateFileW(outputPath.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hFile != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz;
            GetFileSizeEx(hFile, &sz);
            CloseHandle(hFile);
            if (sz.QuadPart > 1024) {
                DeleteFileW(videoPath.c_str());
                DeleteFileW(audioPath.c_str());
                return true;
            }
        }
        return false;
    };

    // Strategy 1: Explicit video+audio stream mapping with fast copy (~1 second)
    std::wstring cmd = L"\"" + ffmpeg + L"\" -y -i \"" + videoPath + L"\" -i \"" + audioPath + L"\" -map 0:v:0 -map 1:a:0 -c copy -movflags +faststart \"" + outputPath + L"\"";
    if (runMergeCmd(cmd, 60000)) return true;

    // Strategy 2: Transcode audio (e.g. Opus/WebM -> AAC) while copying video
    std::wstring cmd2 = L"\"" + ffmpeg + L"\" -y -i \"" + videoPath + L"\" -i \"" + audioPath + L"\" -map 0:v:0 -map 1:a:0 -c:v copy -c:a aac -b:a 192k -movflags +faststart \"" + outputPath + L"\"";
    if (runMergeCmd(cmd2, 120000)) return true;

    // Strategy 3: Auto-map in case stream order differs
    std::wstring cmd3 = L"\"" + ffmpeg + L"\" -y -i \"" + videoPath + L"\" -i \"" + audioPath + L"\" -c:v copy -c:a aac -b:a 192k -movflags +faststart \"" + outputPath + L"\"";
    if (runMergeCmd(cmd3, 120000)) return true;

    if (!allowVideoOnlyFallback) {
        return false;
    }

    // Fallback: preserve video file so user doesn't lose the downloaded stream
    MoveFileExW(videoPath.c_str(), outputPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    DeleteFileW(audioPath.c_str());
    return true;
}

static bool IsYouTubeWatchUrl(const std::wstring& url) {
    std::wstring u = url;
    std::transform(u.begin(), u.end(), u.begin(), ::towlower);
    return (u.find(L"youtube.com/watch") != std::wstring::npos ||
            u.find(L"youtu.be/") != std::wstring::npos ||
            u.find(L"youtube.com/shorts") != std::wstring::npos ||
            u.find(L"youtube.com/live") != std::wstring::npos);
}

static bool IsSpecificFacebookVideoUrl(const std::wstring& url) {
    std::wstring u = url;
    std::transform(u.begin(), u.end(), u.begin(), ::towlower);
    return (u.find(L"fb.watch/") != std::wstring::npos ||
            ((u.find(L"facebook.com/") != std::wstring::npos || u.find(L"fb.com/") != std::wstring::npos) &&
             (u.find(L"/watch") != std::wstring::npos || u.find(L"/reel/") != std::wstring::npos ||
              u.find(L"/videos/") != std::wstring::npos || u.find(L"/share/") != std::wstring::npos ||
              u.find(L"story.php") != std::wstring::npos || u.find(L"permalink.php") != std::wstring::npos ||
              u.find(L"v=") != std::wstring::npos)));
}

static bool IsWebVideoPageUrl(const std::wstring& url) {
    std::wstring u = url;
    std::transform(u.begin(), u.end(), u.begin(), ::towlower);
    return IsYouTubeWatchUrl(url) ||
           u.find(L"music.youtube.com/") != std::wstring::npos ||
           u.find(L"facebook.com/") != std::wstring::npos ||
           u.find(L"fb.watch/") != std::wstring::npos ||
           u.find(L"fb.com/") != std::wstring::npos ||
           u.find(L"instagram.com/") != std::wstring::npos ||
           u.find(L"tiktok.com/") != std::wstring::npos ||
           u.find(L"twitter.com/") != std::wstring::npos ||
           u.find(L"x.com/") != std::wstring::npos ||
           u.find(L"vimeo.com/") != std::wstring::npos ||
           u.find(L"reddit.com/") != std::wstring::npos ||
           u.find(L"dailymotion.com/") != std::wstring::npos ||
           u.find(L"soundcloud.com/") != std::wstring::npos ||
           u.find(L"bandcamp.com/") != std::wstring::npos ||
           u.find(L"mixcloud.com/") != std::wstring::npos ||
           u.find(L"audiomack.com/") != std::wstring::npos ||
           u.find(L"twitch.tv/") != std::wstring::npos;
}

static bool IsFallbackExtractablePageUrl(const std::wstring& url) {
    std::wstring u = url;
    std::transform(u.begin(), u.end(), u.begin(), ::towlower);
    if (u.find(L"facebook.com/") != std::wstring::npos || u.find(L"fb.com/") != std::wstring::npos || u.find(L"fb.watch/") != std::wstring::npos) {
        return IsSpecificFacebookVideoUrl(url);
    }
    return IsWebVideoPageUrl(url);
}

static std::wstring ToLowerAsciiW(std::wstring s) {
    for (wchar_t& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = (wchar_t)(ch - L'A' + L'a');
    }
    return s;
}

static std::string ToLowerAsciiA(std::string s) {
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    }
    return s;
}

static std::wstring ExtractUrlHostLower(const std::wstring& url) {
    size_t schemeEnd = url.find(L"://");
    size_t hostStart = (schemeEnd != std::wstring::npos) ? (schemeEnd + 3) : 0;
    size_t authAt = url.find(L'@', hostStart);
    size_t slashPos = url.find_first_of(L"/?#", hostStart);
    if (authAt != std::wstring::npos && (slashPos == std::wstring::npos || authAt < slashPos)) {
        hostStart = authAt + 1;
    }
    size_t hostEnd = url.find_first_of(L":/?#", hostStart);
    std::wstring host = (hostEnd == std::wstring::npos) ? url.substr(hostStart) : url.substr(hostStart, hostEnd - hostStart);
    return ToLowerAsciiW(host);
}

static bool HostMatchesDomain(const std::wstring& host, const std::wstring& domain) {
    if (host == domain) return true;
    if (host.length() > domain.length() + 1) {
        size_t pos = host.length() - domain.length();
        if (host[pos - 1] == L'.' && host.compare(pos, domain.length(), domain) == 0) {
            return true;
        }
    }
    return false;
}

static bool IsGoogleVideoUrl(const std::wstring& url) {
    return HostMatchesDomain(ExtractUrlHostLower(url), L"googlevideo.com");
}

static bool IsGoogleDriveUrl(const std::wstring& url) {
    std::wstring host = ExtractUrlHostLower(url);
    return HostMatchesDomain(host, L"drive.google.com") ||
           HostMatchesDomain(host, L"drive.usercontent.google.com") ||
           HostMatchesDomain(host, L"docs.google.com");
}

static bool IsGoogleDomainUrl(const std::wstring& url) {
    std::wstring host = ExtractUrlHostLower(url);
    return HostMatchesDomain(host, L"google.com") ||
           HostMatchesDomain(host, L"googleapis.com") ||
           HostMatchesDomain(host, L"googleusercontent.com") ||
           HostMatchesDomain(host, L"googlevideo.com") ||
           HostMatchesDomain(host, L"gvt1.com") ||
           HostMatchesDomain(host, L"gvt2.com") ||
           HostMatchesDomain(host, L"ggpht.com") ||
           HostMatchesDomain(host, L"gstatic.com");
}

static bool ShouldUseCurlFallback(const std::wstring& url) {
    if (IsGoogleDomainUrl(url)) return false;
    std::wstring urlLow = ToLowerAsciiW(url);
    if (urlLow.find(L"x-goog-signature=") != std::wstring::npos ||
        urlLow.find(L"x-goog-algorithm=") != std::wstring::npos ||
        urlLow.find(L"goog-credential=") != std::wstring::npos) {
        return false;
    }
    return true;
}

static bool ShouldSendCookiesToUrl(const std::wstring& reqUrl, const std::wstring& origUrl) {
    std::wstring urlLow = ToLowerAsciiW(reqUrl);
    // Signed CDN URLs embed authentication in query params; foreign cookies trigger 400/403 on GCS/GFE/S3.
    if (urlLow.find(L"x-goog-signature=") != std::wstring::npos ||
        urlLow.find(L"x-amz-signature=") != std::wstring::npos ||
        urlLow.find(L"goog-credential=") != std::wstring::npos) {
        return false;
    }

    std::wstring reqHost = ExtractUrlHostLower(reqUrl);
    std::wstring origHost = ExtractUrlHostLower(origUrl);
    if (reqHost.empty() || origHost.empty()) return true;
    if (reqHost == origHost) return true;

    // Public/binary Google CDN endpoints reject unrelated portal cookies after redirects.
    if (HostMatchesDomain(reqHost, L"storage.googleapis.com") ||
        HostMatchesDomain(reqHost, L"storage.cloud.google.com") ||
        HostMatchesDomain(reqHost, L"firebasestorage.googleapis.com") ||
        HostMatchesDomain(reqHost, L"dl.google.com") ||
        HostMatchesDomain(reqHost, L"gvt1.com") ||
        HostMatchesDomain(reqHost, L"gvt2.com") ||
        HostMatchesDomain(reqHost, L"googlevideo.com")) {
        return false;
    }

    // Preserve Google session cookies across Drive / Takeout / usercontent hops.
    bool reqGoogleAuth = HostMatchesDomain(reqHost, L"google.com") || HostMatchesDomain(reqHost, L"googleusercontent.com");
    bool origGoogleAuth = HostMatchesDomain(origHost, L"google.com") || HostMatchesDomain(origHost, L"googleusercontent.com");
    if (reqGoogleAuth && origGoogleAuth) {
        return true;
    }

    return false;
}

static bool IsStrictlyRateLimitedCloudUrl(const std::wstring& url) {
    std::wstring host = ExtractUrlHostLower(url);
    return IsGoogleDriveUrl(url) ||
           HostMatchesDomain(host, L"takeout.google.com") ||
           HostMatchesDomain(host, L"takeout-download.usercontent.google.com") ||
           HostMatchesDomain(host, L"googleusercontent.com") ||
           HostMatchesDomain(host, L"storage.googleapis.com") ||
           HostMatchesDomain(host, L"storage.cloud.google.com") ||
           HostMatchesDomain(host, L"firebasestorage.googleapis.com") ||
           HostMatchesDomain(host, L"dl.google.com") ||
           HostMatchesDomain(host, L"gvt1.com") ||
           HostMatchesDomain(host, L"gvt2.com") ||
           HostMatchesDomain(host, L"oaiusercontent.com") ||
           HostMatchesDomain(host, L"chatgpt.com");
}

static bool IsCloudOrProtectedUrl(const std::wstring& url) {
    std::wstring host = ExtractUrlHostLower(url);
    return IsStrictlyRateLimitedCloudUrl(url) ||
           IsGoogleDomainUrl(url) ||
           HostMatchesDomain(host, L"dropbox.com") ||
           HostMatchesDomain(host, L"mediafire.com") ||
           HostMatchesDomain(host, L"1drv.ms") ||
           HostMatchesDomain(host, L"onedrive.live.com");
}

static int GetRecommendedMaxConnections(const std::wstring& url, int userConns) {
    std::wstring host = ExtractUrlHostLower(url);
    if (IsGoogleDriveUrl(url) ||
        HostMatchesDomain(host, L"takeout.google.com") ||
        HostMatchesDomain(host, L"takeout-download.usercontent.google.com") ||
        HostMatchesDomain(host, L"googleusercontent.com") ||
        HostMatchesDomain(host, L"oaiusercontent.com") ||
        HostMatchesDomain(host, L"chatgpt.com")) {
        return (std::min)(userConns, 4);
    }
    if (HostMatchesDomain(host, L"storage.googleapis.com") ||
        HostMatchesDomain(host, L"storage.cloud.google.com") ||
        HostMatchesDomain(host, L"firebasestorage.googleapis.com") ||
        HostMatchesDomain(host, L"dl.google.com") ||
        HostMatchesDomain(host, L"gvt1.com") ||
        HostMatchesDomain(host, L"gvt2.com") ||
        HostMatchesDomain(host, L"dropbox.com") ||
        HostMatchesDomain(host, L"mediafire.com") ||
        HostMatchesDomain(host, L"1drv.ms") ||
        HostMatchesDomain(host, L"onedrive.live.com")) {
        return (std::min)(userConns, 8);
    }
    return userConns;
}

static std::string DecodeMinimalHtmlEntitiesA(std::string s) {
    size_t p = 0;
    while ((p = s.find("&amp;", p)) != std::string::npos) {
        s.replace(p, 5, "&");
        p += 1;
    }
    return s;
}

static std::string UrlEncodeQueryComponentA(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

static std::string ExtractHtmlAttrA(const std::string& tagOrig, const std::string& tagLower, const std::string& attrName) {
    std::string pattern = attrName + "=";
    size_t pos = 0;
    while ((pos = tagLower.find(pattern, pos)) != std::string::npos) {
        if (pos > 0) {
            char prev = tagLower[pos - 1];
            if (prev != ' ' && prev != '\t' && prev != '\r' && prev != '\n') {
                pos += pattern.size();
                continue;
            }
        }
        size_t valStart = pos + pattern.size();
        while (valStart < tagOrig.size() && (tagOrig[valStart] == ' ' || tagOrig[valStart] == '\t')) valStart++;
        if (valStart >= tagOrig.size()) return "";
        char quote = tagOrig[valStart];
        if (quote == '"' || quote == '\'') {
            valStart++;
            size_t valEnd = tagOrig.find(quote, valStart);
            if (valEnd == std::string::npos) return "";
            return DecodeMinimalHtmlEntitiesA(tagOrig.substr(valStart, valEnd - valStart));
        }
        size_t valEnd = tagOrig.find_first_of(" \t\r\n>", valStart);
        return DecodeMinimalHtmlEntitiesA((valEnd == std::string::npos) ? tagOrig.substr(valStart) : tagOrig.substr(valStart, valEnd - valStart));
    }
    return "";
}

static bool TryResolveGoogleDriveConfirmUrl(HINTERNET hRequest, const std::wstring& currentUrl, std::wstring& outNextUrl) {
    outNextUrl.clear();
    std::string htmlStr;
    htmlStr.reserve(32768);
    char chunk[16384];
    DWORD bytesRead = 0;
    while (htmlStr.size() < 262144 && WinHttpReadData(hRequest, chunk, sizeof(chunk), &bytesRead) && bytesRead > 0) {
        htmlStr.append(chunk, bytesRead);
    }
    if (htmlStr.empty()) return false;

    std::string htmlLower = ToLowerAsciiA(htmlStr);

    // 1. Parse modern Google Drive <form id="download-form" ...> with hidden inputs (id, export, confirm, uuid, at, authuser)
    size_t formScan = 0;
    while ((formScan = htmlLower.find("<form", formScan)) != std::string::npos) {
        size_t tagEnd = htmlLower.find('>', formScan);
        if (tagEnd == std::string::npos) break;
        std::string formTagOrig = htmlStr.substr(formScan, tagEnd - formScan + 1);
        std::string formTagLow = htmlLower.substr(formScan, tagEnd - formScan + 1);
        size_t formClose = htmlLower.find("</form", tagEnd);
        size_t bodyEnd = (formClose != std::string::npos) ? formClose : htmlLower.size();

        std::string actionAttr = ExtractHtmlAttrA(formTagOrig, formTagLow, "action");
        std::string formIdAttr = ToLowerAsciiA(ExtractHtmlAttrA(formTagOrig, formTagLow, "id"));

        std::vector<std::pair<std::string, std::string>> params;
        bool hasConfirmOrUuid = false;
        size_t inpScan = tagEnd + 1;
        while (inpScan < bodyEnd && (inpScan = htmlLower.find("<input", inpScan)) != std::string::npos && inpScan < bodyEnd) {
            size_t inpEnd = htmlLower.find('>', inpScan);
            if (inpEnd == std::string::npos || inpEnd >= bodyEnd) break;
            std::string inpOrig = htmlStr.substr(inpScan, inpEnd - inpScan + 1);
            std::string inpLow = htmlLower.substr(inpScan, inpEnd - inpScan + 1);
            std::string inpType = ToLowerAsciiA(ExtractHtmlAttrA(inpOrig, inpLow, "type"));
            std::string inpName = ExtractHtmlAttrA(inpOrig, inpLow, "name");
            std::string inpVal = ExtractHtmlAttrA(inpOrig, inpLow, "value");
            if (!inpName.empty() && inpType != "submit" && inpType != "button" && inpType != "reset") {
                std::string nameLow = ToLowerAsciiA(inpName);
                if (nameLow == "confirm" || nameLow == "uuid") hasConfirmOrUuid = true;
                params.push_back({ inpName, inpVal });
            }
            inpScan = inpEnd + 1;
        }

        std::string actionLow = ToLowerAsciiA(actionAttr);
        bool looksLikeDownloadForm = (formIdAttr == "download-form") || hasConfirmOrUuid ||
                                     (actionLow.find("download") != std::string::npos && !params.empty());
        if (looksLikeDownloadForm && !params.empty()) {
            std::wstring baseUrl = currentUrl;
            if (!actionAttr.empty()) {
                int wlen = MultiByteToWideChar(CP_UTF8, 0, actionAttr.c_str(), -1, NULL, 0);
                if (wlen > 1) {
                    std::wstring wAction(wlen - 1, 0);
                    MultiByteToWideChar(CP_UTF8, 0, actionAttr.c_str(), -1, &wAction[0], wlen);
                    std::vector<wchar_t> combBuf(16384, 0);
                    DWORD combLen = (DWORD)combBuf.size();
                    if (SUCCEEDED(UrlCombineW(currentUrl.c_str(), wAction.c_str(), combBuf.data(), &combLen, 0))) {
                        baseUrl = combBuf.data();
                    } else {
                        baseUrl = wAction;
                    }
                }
            } else {
                size_t qPos = baseUrl.find(L'?');
                if (qPos != std::wstring::npos) baseUrl = baseUrl.substr(0, qPos);
            }

            std::string queryAppend;
            for (const auto& kv : params) {
                if (!queryAppend.empty()) queryAppend += "&";
                queryAppend += UrlEncodeQueryComponentA(kv.first) + "=" + UrlEncodeQueryComponentA(kv.second);
            }
            int qWlen = MultiByteToWideChar(CP_UTF8, 0, queryAppend.c_str(), -1, NULL, 0);
            if (qWlen > 1) {
                std::wstring wQuery(qWlen - 1, 0);
                MultiByteToWideChar(CP_UTF8, 0, queryAppend.c_str(), -1, &wQuery[0], qWlen);
                std::wstring candidate = baseUrl;
                candidate += (candidate.find(L'?') == std::wstring::npos ? L"?" : L"&");
                candidate += wQuery;
                if (candidate != currentUrl) {
                    outNextUrl = candidate;
                    return true;
                }
            }
        }
        formScan = bodyEnd + 1;
    }

    // 2. Legacy Drive <a href="...confirm=..."> link or raw confirm= token / download_warning cookie hint
    size_t anchorScan = 0;
    while ((anchorScan = htmlLower.find("<a", anchorScan)) != std::string::npos) {
        size_t tagEnd = htmlLower.find('>', anchorScan);
        if (tagEnd == std::string::npos) break;
        std::string hrefAttr = ExtractHtmlAttrA(htmlStr.substr(anchorScan, tagEnd - anchorScan + 1),
                                                htmlLower.substr(anchorScan, tagEnd - anchorScan + 1), "href");
        std::string hrefLow = ToLowerAsciiA(hrefAttr);
        if (hrefLow.find("confirm=") != std::string::npos) {
            int wlen = MultiByteToWideChar(CP_UTF8, 0, hrefAttr.c_str(), -1, NULL, 0);
            if (wlen > 1) {
                std::wstring wHref(wlen - 1, 0);
                MultiByteToWideChar(CP_UTF8, 0, hrefAttr.c_str(), -1, &wHref[0], wlen);
                std::vector<wchar_t> combBuf(16384, 0);
                DWORD combLen = (DWORD)combBuf.size();
                std::wstring candidate = SUCCEEDED(UrlCombineW(currentUrl.c_str(), wHref.c_str(), combBuf.data(), &combLen, 0))
                    ? std::wstring(combBuf.data()) : wHref;
                if (candidate != currentUrl) {
                    outNextUrl = candidate;
                    return true;
                }
            }
        }
        anchorScan = tagEnd + 1;
    }

    std::string confirmToken;
    size_t confPos = htmlLower.find("confirm=");
    if (confPos != std::string::npos) {
        size_t valStart = confPos + 8;
        size_t valEnd = htmlStr.find_first_of("&\"'<> \r\n", valStart);
        confirmToken = (valEnd == std::string::npos) ? htmlStr.substr(valStart) : htmlStr.substr(valStart, valEnd - valStart);
    }
    if (confirmToken.empty() && htmlLower.find("download_warning") != std::string::npos) {
        confirmToken = "t";
    }
    if (!confirmToken.empty() && ToLowerAsciiW(currentUrl).find(L"confirm=") == std::wstring::npos) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, confirmToken.c_str(), -1, NULL, 0);
        if (wlen > 1) {
            std::wstring wtok(wlen - 1, 0);
            MultiByteToWideChar(CP_UTF8, 0, confirmToken.c_str(), -1, &wtok[0], wlen);
            outNextUrl = currentUrl;
            outNextUrl += (outNextUrl.find(L'?') == std::wstring::npos ? L"?" : L"&");
            outNextUrl += L"confirm=" + wtok;
            return true;
        }
    }
    return false;
}

static bool IsExpectedWebResponseFilename(const std::wstring& fileName, bool isJson) {
    std::wstring fn = ToLowerAsciiW(fileName);
    auto endsWith = [&](const wchar_t* suf) -> bool {
        size_t slen = wcslen(suf);
        return fn.size() >= slen && fn.compare(fn.size() - slen, slen, suf) == 0;
    };
    if (isJson) return endsWith(L".json");
    return endsWith(L".html") || endsWith(L".htm") || endsWith(L".xhtml") || endsWith(L".svg");
}

static bool TryResolveHtmlMetaRefreshUrl(HINTERNET hRequest, const std::wstring& currentUrl, std::wstring& outNextUrl) {
    outNextUrl.clear();
    std::string htmlStr;
    htmlStr.reserve(16384);
    char chunk[8192];
    DWORD bytesRead = 0;
    while (htmlStr.size() < 65536 && WinHttpReadData(hRequest, chunk, sizeof(chunk), &bytesRead) && bytesRead > 0) {
        htmlStr.append(chunk, bytesRead);
    }
    if (htmlStr.empty()) return false;

    std::string htmlLower = ToLowerAsciiA(htmlStr);
    size_t metaPos = 0;
    while ((metaPos = htmlLower.find("<meta", metaPos)) != std::string::npos) {
        size_t tagEnd = htmlLower.find('>', metaPos);
        if (tagEnd == std::string::npos) break;
        std::string tagOrig = htmlStr.substr(metaPos, tagEnd - metaPos + 1);
        std::string tagLow = htmlLower.substr(metaPos, tagEnd - metaPos + 1);
        std::string httpEquiv = ToLowerAsciiA(ExtractHtmlAttrA(tagOrig, tagLow, "http-equiv"));
        if (httpEquiv == "refresh") {
            std::string content = ExtractHtmlAttrA(tagOrig, tagLow, "content");
            std::string contentLow = ToLowerAsciiA(content);
            size_t urlPos = contentLow.find("url=");
            if (urlPos != std::string::npos) {
                std::string rawTarget = content.substr(urlPos + 4);
                while (!rawTarget.empty() && (rawTarget.front() == ' ' || rawTarget.front() == '\'' || rawTarget.front() == '"')) rawTarget.erase(0, 1);
                while (!rawTarget.empty() && (rawTarget.back() == ' ' || rawTarget.back() == '\'' || rawTarget.back() == '"')) rawTarget.pop_back();
                if (!rawTarget.empty()) {
                    int wlen = MultiByteToWideChar(CP_UTF8, 0, rawTarget.c_str(), -1, NULL, 0);
                    if (wlen > 1) {
                        std::wstring wTarget(wlen - 1, 0);
                        MultiByteToWideChar(CP_UTF8, 0, rawTarget.c_str(), -1, &wTarget[0], wlen);
                        std::vector<wchar_t> combBuf(16384, 0);
                        DWORD combLen = (DWORD)combBuf.size();
                        std::wstring resolved = SUCCEEDED(UrlCombineW(currentUrl.c_str(), wTarget.c_str(), combBuf.data(), &combLen, 0))
                            ? std::wstring(combBuf.data()) : wTarget;
                        if (!resolved.empty() && resolved != currentUrl &&
                            (resolved.find(L"http://") == 0 || resolved.find(L"https://") == 0)) {
                            outNextUrl = resolved;
                            return true;
                        }
                    }
                }
            }
        }
        metaPos = tagEnd + 1;
    }
    return false;
}

static std::wstring NormalizeGoogleDriveUrl(const std::wstring& inUrl) {
    std::wstring u = inUrl;
    size_t fileD = u.find(L"/file/d/");
    if (fileD != std::wstring::npos) {
        size_t idStart = fileD + 8;
        size_t idEnd = u.find_first_of(L"/?#", idStart);
        std::wstring id = (idEnd == std::wstring::npos) ? u.substr(idStart) : u.substr(idStart, idEnd - idStart);
        if (!id.empty()) {
            return L"https://drive.usercontent.google.com/download?id=" + id + L"&export=download";
        }
    }
    size_t openId = u.find(L"open?id=");
    if (openId != std::wstring::npos) {
        size_t idStart = openId + 8;
        size_t idEnd = u.find_first_of(L"&#", idStart);
        std::wstring id = (idEnd == std::wstring::npos) ? u.substr(idStart) : u.substr(idStart, idEnd - idStart);
        if (!id.empty()) {
            return L"https://drive.usercontent.google.com/download?id=" + id + L"&export=download";
        }
    }
    return inUrl;
}

static std::wstring ExtractFilenameFromContentDisposition(const std::wstring& cd) {
    if (cd.empty()) return L"";

    // 1. filename*=UTF-8''...
    size_t fnStar = cd.find(L"filename*=");
    if (fnStar != std::wstring::npos) {
        size_t valStart = fnStar + 10;
        size_t utf8Pos = cd.find(L"UTF-8''", valStart);
        if (utf8Pos != std::wstring::npos) {
            valStart = utf8Pos + 7;
        }
        size_t valEnd = cd.find(L';', valStart);
        std::wstring encoded = (valEnd == std::wstring::npos) ? cd.substr(valStart) : cd.substr(valStart, valEnd - valStart);
        while (!encoded.empty() && (encoded.front() == L'"' || encoded.front() == L' ' || encoded.front() == L'\'')) encoded.erase(0, 1);
        while (!encoded.empty() && (encoded.back() == L'"' || encoded.back() == L' ' || encoded.back() == L'\'')) encoded.pop_back();

        std::string s(encoded.begin(), encoded.end());
        std::string decoded;
        for (size_t i = 0; i < s.length(); i++) {
            if (s[i] == '%' && i + 2 < s.length()) {
                int ch = 0;
                if (sscanf_s(s.substr(i + 1, 2).c_str(), "%x", &ch) == 1) {
                    decoded += (char)ch;
                    i += 2;
                    continue;
                }
            }
            decoded += s[i];
        }
        int wlen = MultiByteToWideChar(CP_UTF8, 0, decoded.c_str(), -1, NULL, 0);
        if (wlen > 1) {
            std::wstring res(wlen, 0);
            MultiByteToWideChar(CP_UTF8, 0, decoded.c_str(), -1, &res[0], wlen);
            while (!res.empty() && res.back() == L'\0') res.pop_back();
            if (!res.empty()) return res;
        }
    }

    // 2. filename="..." or filename=...
    size_t fn = cd.find(L"filename=");
    if (fn != std::wstring::npos) {
        size_t valStart = fn + 9;
        while (valStart < cd.length() && cd[valStart] == L' ') valStart++;
        if (valStart < cd.length() && cd[valStart] == L'"') {
            valStart++;
            size_t valEnd = cd.find(L'"', valStart);
            if (valEnd != std::wstring::npos) {
                return cd.substr(valStart, valEnd - valStart);
            }
        } else {
            size_t valEnd = cd.find_first_of(L"; \r\n", valStart);
            return (valEnd == std::wstring::npos) ? cd.substr(valStart) : cd.substr(valStart, valEnd - valStart);
        }
    }
    return L"";
}

static std::wstring SanitizeFilename(std::wstring name) {
    const wchar_t invalidChars[] = L"\\/:*?\"<>|";
    for (wchar_t c : invalidChars) {
        std::replace(name.begin(), name.end(), c, L'_');
    }
    while (!name.empty() && (name.front() == L' ' || name.front() == L'.')) name.erase(0, 1);
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
    return name.empty() ? L"download.bin" : name;
}

static bool IsAudioExtension(const std::wstring& extLower) {
    return extLower == L".mp3" || extLower == L".wav" || extLower == L".flac" ||
           extLower == L".aac" || extLower == L".ogg" || extLower == L".m4a" ||
           extLower == L".opus" || extLower == L".wma" || extLower == L".weba";
}

static std::wstring NormalizeAudioFormat(std::wstring fmt) {
    std::transform(fmt.begin(), fmt.end(), fmt.begin(), ::towlower);
    while (!fmt.empty() && (fmt.front() == L'.' || fmt.front() == L' ')) fmt.erase(0, 1);
    while (!fmt.empty() && fmt.back() == L' ') fmt.pop_back();
    if (fmt == L"vorbis") return L"ogg";
    if (fmt == L"mp3" || fmt == L"m4a" || fmt == L"wav" || fmt == L"flac" ||
        fmt == L"aac" || fmt == L"ogg" || fmt == L"opus" || fmt == L"original") {
        return fmt;
    }
    return L"mp3";
}

static std::wstring GetAudioOutputExtension(const std::wstring& fmt) {
    std::wstring n = NormalizeAudioFormat(fmt);
    if (n == L"original") return L"m4a";
    return n;
}

static std::wstring StripKnownMediaExtension(std::wstring name) {
    const wchar_t* ext = PathFindExtensionW(name.c_str());
    if (ext && *ext) {
        std::wstring extLower = ext;
        std::transform(extLower.begin(), extLower.end(), extLower.begin(), ::towlower);
        if (IsAudioExtension(extLower) || extLower == L".mp4" || extLower == L".mkv" ||
            extLower == L".webm" || extLower == L".avi" || extLower == L".mov" ||
            extLower == L".flv" || extLower == L".wmv" || extLower == L".m4v" ||
            extLower == L".ogv" || extLower == L".ts") {
            return name.substr(0, name.length() - extLower.length());
        }
    }
    return name;
}

static bool IsGenericMediaFilename(const std::wstring& name) {
    std::wstring lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
    return lower.empty() || lower == L"watch" || lower == L"watch.mp4" ||
           lower == L"videoplayback" || lower == L"videoplayback.mp4" ||
           lower == L"video" || lower == L"video.mp4" ||
           lower == L"facebook" || lower == L"facebook.mp4" ||
           lower == L"reels" || lower == L"reels.mp4" ||
           lower == L"reel" || lower == L"reel.mp4" ||
           lower == L"audio" || lower == L"audio.mp3" || lower == L"audio.m4a" ||
           lower == L"download" || lower == L"download.bin";
}

static std::wstring WriteNetscapeCookiesTempFile(const std::wstring& cookieHeader, const std::wstring& targetUrl, int itemId) {
    if (cookieHeader.empty() || targetUrl.empty()) return L"";

    URL_COMPONENTS urlComp = { 0 };
    urlComp.dwStructSize = sizeof(urlComp);
    wchar_t hostBuf[512] = { 0 };
    urlComp.lpszHostName = hostBuf;
    urlComp.dwHostNameLength = 512;
    if (!WinHttpCrackUrl(targetUrl.c_str(), (DWORD)targetUrl.length(), 0, &urlComp) || wcslen(hostBuf) == 0) {
        return L"";
    }

    std::wstring host = hostBuf;
    std::transform(host.begin(), host.end(), host.begin(), ::towlower);
    std::wstring domain = host;
    size_t dot1 = host.rfind(L'.');
    if (dot1 != std::wstring::npos && dot1 > 0) {
        size_t dot2 = host.rfind(L'.', dot1 - 1);
        if (dot2 != std::wstring::npos) {
            domain = host.substr(dot2); // e.g. ".facebook.com"
        } else {
            domain = L"." + host;
        }
    }

    wchar_t tempDir[MAX_PATH] = { 0 };
    if (GetTempPathW(MAX_PATH, tempDir) == 0) return L"";
    wchar_t cookiePath[MAX_PATH] = { 0 };
    swprintf_s(cookiePath, L"%stafim_ck_%d_%lu.txt", tempDir, itemId, GetTickCount());

    auto wideToUtf8 = [](const std::wstring& w) -> std::string {
        if (w.empty()) return "";
        int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, NULL, 0, NULL, NULL);
        if (len <= 0) return "";
        std::string out(len, 0);
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &out[0], len, NULL, NULL);
        while (!out.empty() && out.back() == '\0') out.pop_back();
        return out;
    };

    std::string domainUtf8 = wideToUtf8(domain);
    std::string rawCookiesUtf8 = wideToUtf8(cookieHeader);
    if (domainUtf8.empty() || rawCookiesUtf8.empty()) return L"";

    std::string outText = "# Netscape HTTP Cookie File\n";
    size_t pos = 0;
    int count = 0;
    while (pos < rawCookiesUtf8.length()) {
        size_t semi = rawCookiesUtf8.find(';', pos);
        std::string pair = (semi == std::string::npos) ? rawCookiesUtf8.substr(pos) : rawCookiesUtf8.substr(pos, semi - pos);
        while (!pair.empty() && (pair.front() == ' ' || pair.front() == '\t')) pair.erase(0, 1);
        while (!pair.empty() && (pair.back() == ' ' || pair.back() == '\t' || pair.back() == '\r' || pair.back() == '\n')) pair.pop_back();
        size_t eq = pair.find('=');
        if (eq != std::string::npos && eq > 0) {
            std::string name = pair.substr(0, eq);
            std::string val = pair.substr(eq + 1);
            if (!name.empty() && name.find('\t') == std::string::npos && name.find('\n') == std::string::npos &&
                val.find('\t') == std::string::npos && val.find('\n') == std::string::npos) {
                outText += domainUtf8 + "\tTRUE\t/\tTRUE\t2147483647\t" + name + "\t" + val + "\n";
                count++;
            }
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }

    if (count == 0) return L"";
    HANDLE hFile = CreateFileW(cookiePath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return L"";
    DWORD written = 0;
    WriteFile(hFile, outText.data(), (DWORD)outText.size(), &written, NULL);
    CloseHandle(hFile);
    return cookiePath;
}

static std::wstring Utf8ToWideStr(const std::string& utf8) {
    if (utf8.empty()) return L"";
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, NULL, 0);
    if (wlen <= 0) return L"";
    std::wstring out(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &out[0], wlen);
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

static std::wstring DetectExtensionFromUrlOrMime(const std::wstring& url) {
    std::wstring u = url;
    size_t q = u.find(L'?');
    if (q != std::wstring::npos) u = u.substr(0, q);
    std::transform(u.begin(), u.end(), u.begin(), ::towlower);
    const wchar_t* exts[] = { L".mp3", L".m4a", L".aac", L".wav", L".flac", L".ogg", L".opus", L".webm", L".mp4" };
    for (auto e : exts) {
        size_t len = wcslen(e);
        if (u.length() >= len && u.compare(u.length() - len, len, e) == 0) {
            return std::wstring(e + 1);
        }
    }
    std::wstring fullLower = url;
    std::transform(fullLower.begin(), fullLower.end(), fullLower.begin(), ::towlower);
    if (fullLower.find(L"mime=audio%2fwebm") != std::wstring::npos || fullLower.find(L"mime=audio/webm") != std::wstring::npos) return L"webm";
    if (fullLower.find(L"mime=audio%2fmp4") != std::wstring::npos || fullLower.find(L"mime=audio/mp4") != std::wstring::npos) return L"m4a";
    if (fullLower.find(L"mime=audio%2fmpeg") != std::wstring::npos || fullLower.find(L"mime=audio/mpeg") != std::wstring::npos) return L"mp3";
    return L"";
}

static void UpdateItemCategoryFromExt(DownloadItem* item) {
    if (!item) return;
    if (item->audioOnly) {
        item->category = L"Music";
        return;
    }
    std::wstring ext = PathFindExtensionW(item->fileName.c_str());
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    if (ext == L".zip" || ext == L".rar" || ext == L".7z" || ext == L".tar" || ext == L".gz") {
        item->category = L"Compressed";
    } else if (ext == L".exe" || ext == L".msi" || ext == L".bat" || ext == L".cmd") {
        item->category = L"Programs";
    } else if (ext == L".mp4" || ext == L".mkv" || ext == L".avi" || ext == L".webm" || ext == L".ogv" || ext == L".mov") {
        item->category = L"Video";
    } else if (IsAudioExtension(ext)) {
        item->category = L"Music";
    } else if (ext == L".pdf" || ext == L".doc" || ext == L".docx" || ext == L".txt" || ext == L".epub" || ext == L".xlsx" || ext == L".pptx") {
        item->category = L"Documents";
    }
}

static void RemoveQueryParam(std::wstring& url, const std::wstring& key) {
    std::wstring needle = key + L"=";
    size_t pos = 0;
    while ((pos = url.find(needle, pos)) != std::wstring::npos) {
        if (pos > 0 && url[pos - 1] != L'?' && url[pos - 1] != L'&') {
            pos += needle.size();
            continue;
        }
        size_t end = url.find(L'&', pos);
        if (end == std::wstring::npos) {
            url.erase(pos);
            while (!url.empty() && (url.back() == L'?' || url.back() == L'&')) url.pop_back();
            break;
        }
        url.erase(pos, end - pos + 1);
    }
}

static std::wstring SanitizeGoogleVideoUrl(std::wstring url) {
    const wchar_t* keys[] = {
        L"range", L"rn", L"rbuf", L"ump", L"sq", L"alr", L"srfvp",
        L"begin", L"len", L"bytestart", L"byteend", L"cmo"
    };
    for (auto k : keys) RemoveQueryParam(url, k);
    return url;
}

static std::wstring LocateYtDlp() {
    // 1. Current application directory
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(NULL, exePath, MAX_PATH);
    PathRemoveFileSpecW(exePath);
    wchar_t local[MAX_PATH];
    PathCombineW(local, exePath, L"yt-dlp.exe");
    if (GetFileAttributesW(local) != INVALID_FILE_ATTRIBUTES) {
        return local;
    }

    // 2. System PATH via SearchPathW
    wchar_t pathBuf[MAX_PATH] = { 0 };
    if (SearchPathW(NULL, L"yt-dlp.exe", NULL, MAX_PATH, pathBuf, NULL) > 0) {
        return pathBuf;
    }

    // 3. Check Python scripts directories in LocalAppData
    wchar_t localAppData[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, localAppData))) {
        std::wstring pyDir = std::wstring(localAppData) + L"\\Programs\\Python";
        std::wstring searchSub = pyDir + L"\\Python*";
        WIN32_FIND_DATAW ffd;
        HANDLE hSub = FindFirstFileW(searchSub.c_str(), &ffd);
        if (hSub != INVALID_HANDLE_VALUE) {
            do {
                if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    std::wstring candidate = pyDir + L"\\" + ffd.cFileName + L"\\Scripts\\yt-dlp.exe";
                    if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        FindClose(hSub);
                        return candidate;
                    }
                }
            } while (FindNextFileW(hSub, &ffd));
            FindClose(hSub);
        }
    }

    std::wstring appYtDlp = GetAppDirectory() + L"\\yt-dlp.exe";
    if (GetFileAttributesW(appYtDlp.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return appYtDlp;
    }

    std::lock_guard<std::mutex> lock(g_toolBootstrapMutex);
    if (GetFileAttributesW(appYtDlp.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return appYtDlp;
    }
    DownloadComponentFile(L"https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe", appYtDlp);
    if (GetFileAttributesW(appYtDlp.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return appYtDlp;
    }

    return L"";
}

class DownloadTask {
public:
    DownloadTask(std::shared_ptr<DownloadItem> item, IDownloadCallback* cb)
        : m_item(item), m_callback(cb), m_isPaused(false), m_isCanceled(false), m_isRunning(false), m_hChildProcess(NULL) {}

    ~DownloadTask() {
        Stop();
    }

    void Start() {
        if (m_isRunning) return;
        if (m_mainThread.joinable()) {
            m_mainThread.join();
        }
        m_isPaused = false;
        m_isCanceled = false;
        m_isRunning = true;
        m_mainThread = std::thread(&DownloadTask::Run, this);
    }

    void Pause() {
        m_isPaused = true;
        if (m_hChildProcess) {
            TerminateProcess(m_hChildProcess, 0);
            CloseHandle(m_hChildProcess);
            m_hChildProcess = NULL;
        }
        if (m_item) {
            m_item->status = DownloadStatus::Paused;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Paused);
        }
    }

    void Cancel() {
        m_isCanceled = true;
        if (m_hChildProcess) {
            TerminateProcess(m_hChildProcess, 1);
            CloseHandle(m_hChildProcess);
            m_hChildProcess = NULL;
        }
        if (m_item) {
            m_item->status = DownloadStatus::Canceled;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Canceled);
        }
    }

    void PauseForShutdown() {
        m_isPaused = true;
        if (m_hChildProcess) {
            TerminateProcess(m_hChildProcess, 0);
            CloseHandle(m_hChildProcess);
            m_hChildProcess = NULL;
        }
        if (m_mainThread.joinable()) {
            m_mainThread.join();
        }
        for (auto& t : m_workerThreads) {
            if (t.joinable()) t.join();
        }
        m_workerThreads.clear();
        m_isRunning = false;
        if (m_item && (m_item->status == DownloadStatus::Downloading || m_item->status == DownloadStatus::Connecting || m_item->status == DownloadStatus::Queued)) {
            m_item->status = DownloadStatus::Paused;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
        }
    }

    void Stop() {
        m_isPaused = true;
        m_isCanceled = true;
        if (m_hChildProcess) {
            TerminateProcess(m_hChildProcess, 1);
            CloseHandle(m_hChildProcess);
            m_hChildProcess = NULL;
        }
        if (m_mainThread.joinable()) {
            m_mainThread.join();
        }
        for (auto& t : m_workerThreads) {
            if (t.joinable()) t.join();
        }
        m_workerThreads.clear();
        m_isRunning = false;
    }

    bool IsRunning() const { return m_isRunning; }
    int GetId() const { return m_item ? m_item->id : 0; }

private:
    std::shared_ptr<DownloadItem> m_item;
    IDownloadCallback* m_callback;
    std::atomic<bool> m_isPaused;
    std::atomic<bool> m_isCanceled;
    std::atomic<bool> m_isRunning;
    HANDLE m_hChildProcess;
    std::thread m_mainThread;
    std::vector<std::thread> m_workerThreads;

    struct SegmentPoolConfig {
        std::vector<ConnectionInfo>* segments = nullptr;
        std::mutex* segMutex = nullptr;
        std::atomic<uint64_t>* aggBytes = nullptr;
        int initialWorkers = 16;
        int maxAllowedSegments = 24;
        int dashTargetSlot = -1; // 0 = video, 1 = audio, -1 = main download
        bool enforceSpeedLimit = true;
    };

    std::wstring BuildRequestHeaders(const std::wstring& ua, const std::wstring& url) const {
        std::wstring hdrs = L"User-Agent: " + ua + L"\r\n"
            L"Accept: */*\r\n"
            L"Accept-Language: en-US,en;q=0.9\r\n";
        if (!m_item->referer.empty()) {
            hdrs += L"Referer: " + m_item->referer + L"\r\n";
        } else if (IsGoogleVideoUrl(url)) {
            hdrs += L"Referer: https://www.youtube.com/\r\n";
        }
        if (IsGoogleVideoUrl(url)) {
            hdrs += L"Origin: https://www.youtube.com\r\n"
                    L"Sec-Fetch-Dest: video\r\n"
                    L"Sec-Fetch-Mode: cors\r\n"
                    L"Sec-Fetch-Site: cross-site\r\n";
        }
        if (!m_item->cookies.empty()) {
            const std::wstring& origUrl = !m_item->originalUrl.empty() ? m_item->originalUrl : m_item->url;
            if (ShouldSendCookiesToUrl(url, origUrl)) {
                hdrs += L"Cookie: " + m_item->cookies + L"\r\n";
            }
        }
        return hdrs;
    }

    int TryStealChunk(SegmentPoolConfig& pool) {
        if (!pool.segments || !pool.segMutex) return -1;
        std::lock_guard<std::mutex> lock(*pool.segMutex);
        auto& segs = *pool.segments;
        if ((int)segs.size() >= pool.maxAllowedSegments) return -1;

        auto now = std::chrono::steady_clock::now();
        int activeWorkers = 0;
        int stalledIdx = -1;
        uint64_t maxStalledRem = 0;
        int bestTailIdx = -1;
        uint64_t maxTailRem = 0;

        for (int i = 0; i < (int)segs.size(); i++) {
            const auto& c = segs[i];
            if (c.endByte < c.startByte) continue;
            uint64_t curPos = c.startByte + c.downloadedBytes;
            if (curPos > c.endByte) continue;
            bool isActive = (c.status == L"Receiving data..." || c.status == L"Connecting..." || c.status == L"Send GET...");
            if (!isActive) continue;

            activeWorkers++;
            uint64_t rem = (c.endByte + 1) - curPos;
            auto stallMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - c.lastProgressTime).count();

            // Prefer splitting chunks that stalled >= 1.5s; otherwise only split >= 2 MB tails once half the pool is idle
            if (rem >= 512 * 1024 && stallMs >= 1500 && rem > maxStalledRem) {
                maxStalledRem = rem;
                stalledIdx = i;
            } else if (rem >= 2ULL * 1024 * 1024 && rem > maxTailRem) {
                maxTailRem = rem;
                bestTailIdx = i;
            }
        }

        int bestIdx = stalledIdx;
        if (bestIdx < 0 && activeWorkers <= (std::max)(2, pool.initialWorkers / 2)) {
            bestIdx = bestTailIdx;
        }
        if (bestIdx < 0) return -1;

        ConnectionInfo& slow = segs[bestIdx];
        uint64_t curPos = slow.startByte + slow.downloadedBytes;
        uint64_t oldEnd = slow.endByte;
        uint64_t rem = (oldEnd + 1) - curPos;
        uint64_t half = (rem / 2) & ~((uint64_t)65535);
        if (half < 256 * 1024) half = rem / 2;
        uint64_t mid = curPos + half - 1;
        if (mid <= curPos || mid >= oldEnd) return -1;

        slow.endByte = mid;

        ConnectionInfo stolen;
        stolen.id = (int)segs.size() + 1;
        stolen.startByte = mid + 1;
        stolen.endByte = oldEnd;
        stolen.downloadedBytes = 0;
        stolen.status = L"Connecting...";
        stolen.lastProgressTime = now;
        segs.push_back(stolen);
        return (int)segs.size() - 1;
    }

    void RunSegmentedWorker(int initialSegIndex, const std::wstring host, INTERNET_PORT port, const std::wstring path,
                            DWORD flags, const std::wstring filePath, SegmentPoolConfig pool) {
        if (!m_item || !pool.segments || !pool.segMutex) return;

        HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
        if (hFile == INVALID_HANDLE_VALUE) {
            std::lock_guard<std::mutex> lock(*pool.segMutex);
            if (initialSegIndex < (int)pool.segments->size()) {
                (*pool.segments)[initialSegIndex].status = L"File open failed";
            }
            return;
        }
        DWORD dwRet = 0;
        DeviceIoControl(hFile, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &dwRet, NULL);

        HANDLE hWriteEv = CreateEventW(NULL, TRUE, TRUE, NULL);
        OVERLAPPED writeOv = {};
        writeOv.hEvent = hWriteEv;
        bool writePending = false;
        auto waitPendingWrite = [&]() {
            if (writePending) {
                DWORD dummy = 0;
                GetOverlappedResult(hFile, &writeOv, &dummy, TRUE);
                writePending = false;
            }
        };

        std::wstring actualUA = !m_item->userAgent.empty() ? m_item->userAgent
            : L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/155.0.0.0 Safari/537.36";
        std::wstring curHost = host;
        INTERNET_PORT curPort = port;
        std::wstring curPath = path;
        DWORD curFlags = flags;
        std::wstring curUrl = m_item->url;
        bool triedUAFallback = false;
        int redirectHops = 0;
        bool useHttp2 = IsGoogleVideoUrl(curUrl);
        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        DWORD secFlags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                         SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;

        HINTERNET hSession = NULL;
        HINTERNET hConnect = NULL;
        auto closeConn = [&]() {
            if (hConnect) { WinHttpCloseHandle(hConnect); hConnect = NULL; }
            if (hSession) { WinHttpCloseHandle(hSession); hSession = NULL; }
        };
        auto cleanupAll = [&]() {
            waitPendingWrite();
            closeConn();
            FlushFileBuffers(hFile);
            CloseHandle(hFile);
            if (hWriteEv) CloseHandle(hWriteEv);
        };
        auto ensureConn = [&]() -> bool {
            if (hSession && hConnect) return true;
            closeConn();
            hSession = WinHttpOpen(actualUA.c_str(),
                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!hSession) return false;
            ConfigureWinHttpSession(hSession, redirectPolicy);
            hConnect = WinHttpConnect(hSession, curHost.c_str(), curPort, 0);
            if (!hConnect) {
                WinHttpCloseHandle(hSession);
                hSession = NULL;
                return false;
            }
            return true;
        };

        std::vector<char> bufs[2] = { std::vector<char>(256 * 1024), std::vector<char>(256 * 1024) };
        int curBuf = 0;
        int segIdx = initialSegIndex;
        const int maxRetries = 10;

        while (segIdx >= 0 && !m_isPaused && !m_isCanceled) {
            {
                std::lock_guard<std::mutex> lock(*pool.segMutex);
                if (segIdx >= (int)pool.segments->size()) break;
                const auto& seg = (*pool.segments)[segIdx];
                uint64_t segLen = (seg.endByte >= seg.startByte) ? (seg.endByte - seg.startByte + 1) : 0;
                if (segLen > 0 && seg.downloadedBytes >= segLen) {
                    (*pool.segments)[segIdx].status = L"Complete";
                    segIdx = -1;
                }
            }
            if (segIdx < 0) {
                segIdx = TryStealChunk(pool);
                continue;
            }

            bool chunkCompleted = false;
            for (int attempt = 1; attempt <= maxRetries && !m_isPaused && !m_isCanceled; attempt++) {
                uint64_t currentStart = 0;
                uint64_t segEnd = 0;
                {
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx >= (int)pool.segments->size()) break;
                    auto& seg = (*pool.segments)[segIdx];
                    uint64_t segLen = (seg.endByte >= seg.startByte) ? (seg.endByte - seg.startByte + 1) : 0;
                    if (segLen > 0 && seg.downloadedBytes >= segLen) {
                        seg.status = L"Complete";
                        chunkCompleted = true;
                        break;
                    }
                    currentStart = seg.startByte + seg.downloadedBytes;
                    segEnd = seg.endByte;
                    seg.status = (attempt == 1) ? L"Connecting..." : (L"Reconnecting attempt " + std::to_wstring(attempt) + L"/10...");
                }
                if (m_callback) m_callback->OnProgress(m_item->id);

                if (!ensureConn()) {
                    if (attempt < maxRetries && !m_isPaused && !m_isCanceled) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(500 * (attempt > 3 ? 3 : attempt)));
                        continue;
                    }
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx < (int)pool.segments->size()) (*pool.segments)[segIdx].status = L"Connect failed";
                    break;
                }

                HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", curPath.c_str(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, curFlags);
                if (!hRequest) {
                    closeConn();
                    if (attempt < maxRetries && !m_isPaused && !m_isCanceled) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(500 * (attempt > 3 ? 3 : attempt)));
                        continue;
                    }
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx < (int)pool.segments->size()) (*pool.segments)[segIdx].status = L"Request failed";
                    break;
                }

                ConfigureWinHttpRequest(hRequest, secFlags, redirectPolicy, useHttp2);

                std::wstring browserHdrs = BuildRequestHeaders(actualUA, curUrl);
                if (segEnd >= currentStart) {
                    wchar_t rangeHdr[128];
                    swprintf_s(rangeHdr, L"Range: bytes=%llu-%llu\r\n", currentStart, segEnd);
                    browserHdrs += rangeHdr;
                }
                WinHttpAddRequestHeaders(hRequest, browserHdrs.c_str(), (DWORD)browserHdrs.length(), WINHTTP_ADDREQ_FLAG_ADD);

                {
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx < (int)pool.segments->size()) (*pool.segments)[segIdx].status = L"Send GET...";
                }

                if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                    !WinHttpReceiveResponse(hRequest, NULL)) {
                    WinHttpCloseHandle(hRequest);
                    closeConn(); // Reset potentially stale keep-alive socket before retry
                    if (attempt < maxRetries && !m_isPaused && !m_isCanceled) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(attempt == 1 ? 200 : 1000 * (attempt > 3 ? 3 : attempt)));
                        continue;
                    }
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx < (int)pool.segments->size()) (*pool.segments)[segIdx].status = L"Request failed";
                    break;
                }

                DWORD statusCode = 0;
                DWORD scSize = sizeof(statusCode);
                WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &scSize, WINHTTP_NO_HEADER_INDEX);

                if ((statusCode == 301 || statusCode == 302 || statusCode == 303 || statusCode == 307 || statusCode == 308) && redirectHops < 6) {
                    std::vector<wchar_t> locHeader(8192, 0);
                    DWORD locSize = (DWORD)(locHeader.size() * sizeof(wchar_t));
                    if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, locHeader.data(), &locSize, WINHTTP_NO_HEADER_INDEX)) {
                        std::vector<wchar_t> combBuf(8192, 0);
                        DWORD combLen = (DWORD)combBuf.size();
                        std::wstring nextUrl = SUCCEEDED(UrlCombineW(curUrl.c_str(), locHeader.data(), combBuf.data(), &combLen, 0))
                            ? std::wstring(combBuf.data()) : std::wstring(locHeader.data());
                        URL_COMPONENTS uc = { 0 };
                        uc.dwStructSize = sizeof(uc);
                        std::vector<wchar_t> nh(2048, 0), np(32768, 0);
                        uc.lpszHostName = nh.data(); uc.dwHostNameLength = (DWORD)nh.size();
                        uc.lpszUrlPath = np.data(); uc.dwUrlPathLength = (DWORD)np.size();
                        if (WinHttpCrackUrl(nextUrl.c_str(), (DWORD)nextUrl.length(), 0, &uc)) {
                            std::wstring nextHost(nh.begin(), nh.begin() + uc.dwHostNameLength);
                            if (nextHost != curHost || uc.nPort != curPort) closeConn();
                            curHost = nextHost;
                            curPort = uc.nPort;
                            curPath.assign(np.begin(), np.begin() + uc.dwUrlPathLength);
                            curFlags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
                            curUrl = nextUrl;
                            useHttp2 = IsGoogleVideoUrl(curUrl);
                            redirectHops++;
                            WinHttpCloseHandle(hRequest);
                            if (attempt > 1) attempt--;
                            else attempt = 0;
                            continue;
                        }
                    }
                }

                if ((statusCode == 403 || statusCode == 406) && !triedUAFallback && ShouldUseCurlFallback(curUrl)) {
                    triedUAFallback = true;
                    actualUA = L"curl/8.4.0";
                    WinHttpCloseHandle(hRequest);
                    closeConn();
                    continue;
                }

                if (statusCode == 401 || statusCode == 403) {
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx < (int)pool.segments->size()) {
                        (*pool.segments)[segIdx].status = (statusCode == 401) ? L"HTTP 401" : L"HTTP 403";
                    }
                    WinHttpCloseHandle(hRequest);
                    cleanupAll();
                    return;
                }

                if (statusCode != 200 && statusCode != 206) {
                    WinHttpCloseHandle(hRequest);
                    closeConn();
                    bool willRetry = ((statusCode == 429 || statusCode >= 500) && attempt < maxRetries && !m_isPaused && !m_isCanceled);
                    {
                        std::lock_guard<std::mutex> lock(*pool.segMutex);
                        if (segIdx < (int)pool.segments->size()) {
                            wchar_t stBuf[64];
                            swprintf_s(stBuf, willRetry ? L"Retrying (HTTP %u)..." : L"HTTP %u", statusCode);
                            (*pool.segments)[segIdx].status = stBuf;
                        }
                    }
                    if (willRetry) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1500 * attempt));
                        continue;
                    }
                    cleanupAll();
                    return;
                }

                wchar_t ctBuf[256] = { 0 };
                DWORD ctLen = sizeof(ctBuf);
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, ctBuf, &ctLen, WINHTTP_NO_HEADER_INDEX)) {
                    std::wstring ct = ctBuf;
                    std::transform(ct.begin(), ct.end(), ct.begin(), ::towlower);
                    if (ct.find(L"text/html") != std::wstring::npos && (m_item->totalBytes > 5 * 1024 * 1024 || m_item->fileName.find(L".zip") != std::wstring::npos)) {
                        std::lock_guard<std::mutex> lock(*pool.segMutex);
                        if (segIdx < (int)pool.segments->size()) (*pool.segments)[segIdx].status = L"Address expired";
                        WinHttpCloseHandle(hRequest);
                        cleanupAll();
                        return;
                    }
                }

                if (statusCode == 200) {
                    uint64_t checkStart = 0;
                    {
                        std::lock_guard<std::mutex> lock(*pool.segMutex);
                        if (segIdx < (int)pool.segments->size()) checkStart = (*pool.segments)[segIdx].startByte;
                    }
                    if (checkStart > 0) {
                        std::lock_guard<std::mutex> lock(*pool.segMutex);
                        if (segIdx < (int)pool.segments->size()) (*pool.segments)[segIdx].status = L"Range rejected";
                        WinHttpCloseHandle(hRequest);
                        cleanupAll();
                        return;
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx < (int)pool.segments->size()) (*pool.segments)[segIdx].status = L"Receiving data...";
                }

                DWORD bytesRead = 0;
                auto windowStartTime = std::chrono::steady_clock::now();
                uint64_t bytesReadInWindow = 0;
                bool readError = false;

                while (!m_isPaused && !m_isCanceled) {
                    if (pool.enforceSpeedLimit && m_item && m_item->speedLimitEnabled && m_item->speedLimitKBps > 0) {
                        uint32_t totalLimitKBps = m_item->speedLimitKBps;
                        size_t activeSegs = 1;
                        {
                            std::lock_guard<std::mutex> lock(*pool.segMutex);
                            activeSegs = pool.segments->empty() ? 1 : (size_t)m_item->numConnections;
                            if (activeSegs < 1) activeSegs = 1;
                        }
                        uint64_t workerLimitBytes = ((uint64_t)totalLimitKBps * 1024) / activeSegs;
                        if (workerLimitBytes < 1024) workerLimitBytes = 1024;

                        auto now = std::chrono::steady_clock::now();
                        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - windowStartTime).count();
                        if (elapsedMs < 1000 && bytesReadInWindow >= workerLimitBytes) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1000 - elapsedMs));
                            windowStartTime = std::chrono::steady_clock::now();
                            bytesReadInWindow = 0;
                        } else if (elapsedMs >= 1000) {
                            windowStartTime = now;
                            bytesReadInWindow = 0;
                        }
                    }

                    if (!WinHttpReadData(hRequest, bufs[curBuf].data(), (DWORD)bufs[curBuf].size(), &bytesRead)) {
                        readError = true;
                        break;
                    }
                    if (bytesRead == 0) {
                        break;
                    }

                    // Ensure the prior overlapped buffer finished before reusing writeOv, then write asynchronously in parallel with next socket read
                    waitPendingWrite();

                    uint64_t writeOffset = 0;
                    DWORD toWrite = bytesRead;
                    {
                        std::lock_guard<std::mutex> lock(*pool.segMutex);
                        if (segIdx >= (int)pool.segments->size()) {
                            toWrite = 0;
                        } else {
                            const auto& seg = (*pool.segments)[segIdx];
                            writeOffset = seg.startByte + seg.downloadedBytes;
                            if (seg.endByte >= seg.startByte) {
                                if (writeOffset > seg.endByte) {
                                    toWrite = 0;
                                } else if (writeOffset + toWrite > seg.endByte + 1) {
                                    toWrite = (DWORD)((seg.endByte + 1) - writeOffset);
                                }
                            }
                        }
                    }

                    if (toWrite == 0) break;

                    if (hWriteEv) ResetEvent(hWriteEv);
                    writeOv.Offset = (DWORD)(writeOffset & 0xFFFFFFFFULL);
                    writeOv.OffsetHigh = (DWORD)(writeOffset >> 32);
                    DWORD syncWritten = 0;
                    BOOL wrOk = WriteFile(hFile, bufs[curBuf].data(), toWrite, &syncWritten, &writeOv);
                    if (!wrOk) {
                        if (GetLastError() == ERROR_IO_PENDING) {
                            writePending = true;
                        } else {
                            readError = true;
                            break;
                        }
                    }
                    DWORD bytesWritten = toWrite;
                    curBuf ^= 1;
                    bytesReadInWindow += bytesWritten;

                    bool finishedChunkNow = false;
                    {
                        std::lock_guard<std::mutex> lock(*pool.segMutex);
                        if (segIdx < (int)pool.segments->size()) {
                            auto& seg = (*pool.segments)[segIdx];
                            seg.downloadedBytes += bytesWritten;
                            if (bytesWritten > 0) seg.lastProgressTime = std::chrono::steady_clock::now();
                            if (seg.endByte >= seg.startByte && (seg.startByte + seg.downloadedBytes) >= (seg.endByte + 1)) {
                                seg.status = L"Complete";
                                finishedChunkNow = true;
                            }
                        }
                    }
                    if (pool.aggBytes && bytesWritten > 0) {
                        uint64_t aggTotal = pool.aggBytes->fetch_add(bytesWritten) + bytesWritten;
                        if (pool.dashTargetSlot == 0) {
                            m_item->downloadedBytes = aggTotal;
                            std::lock_guard<std::mutex> itemLock(m_item->connMutex);
                            if (!m_item->connections.empty()) m_item->connections[0].downloadedBytes = aggTotal;
                        } else if (pool.dashTargetSlot == 1) {
                            m_item->audioDownloadedBytes = aggTotal;
                            std::lock_guard<std::mutex> itemLock(m_item->connMutex);
                            if (m_item->connections.size() > 1) m_item->connections[1].downloadedBytes = aggTotal;
                        }
                    }

                    if (finishedChunkNow) break;
                }

                WinHttpCloseHandle(hRequest);
                waitPendingWrite();

                {
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx < (int)pool.segments->size()) {
                        const auto& seg = (*pool.segments)[segIdx];
                        uint64_t targetLen = (seg.endByte >= seg.startByte) ? (seg.endByte - seg.startByte + 1) : 0;
                        if (targetLen > 0 && seg.downloadedBytes >= targetLen) {
                            (*pool.segments)[segIdx].status = L"Complete";
                            chunkCompleted = true;
                        } else if (m_isPaused) {
                            (*pool.segments)[segIdx].status = L"Paused";
                        } else if (m_isCanceled) {
                            (*pool.segments)[segIdx].status = L"Canceled";
                        }
                    }
                }

                if (chunkCompleted || m_isPaused || m_isCanceled) {
                    break;
                }

                closeConn();
                if (attempt < maxRetries && !m_isPaused && !m_isCanceled) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(800));
                    continue;
                }

                {
                    std::lock_guard<std::mutex> lock(*pool.segMutex);
                    if (segIdx < (int)pool.segments->size()) {
                        (*pool.segments)[segIdx].status = readError ? L"Connection lost" : L"Incomplete";
                    }
                }
                break;
            }

            if (chunkCompleted && !m_isPaused && !m_isCanceled) {
                segIdx = TryStealChunk(pool); // Keep worker busy on the tail of any slow active segment!
            } else {
                break;
            }
        }

        cleanupAll();
    }

    bool DownloadStreamAccelerated(const std::wstring& streamUrl, const std::wstring& tempPath,
                                   uint64_t& outTotalBytes, int connSlotIndex, const std::wstring& label, int maxStreams) {
        if (IsGoogleVideoUrl(streamUrl) || maxStreams <= 1) {
            return DownloadSingleStreamDirect(streamUrl, tempPath, outTotalBytes, connSlotIndex, label);
        }

        // Quick Range/length probe so segmented CDNs (e.g. fbcdn.net) can pull at full multi-connection speed
        std::wstring fetchUrl = IsGoogleDriveUrl(streamUrl) ? NormalizeGoogleDriveUrl(streamUrl) : streamUrl;
        std::wstring actualUA = !m_item->userAgent.empty() ? m_item->userAgent
            : L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/155.0.0.0 Safari/537.36";

        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        DWORD secFlags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                         SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        HINTERNET hSession = WinHttpOpen(actualUA.c_str(),
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) {
            return DownloadSingleStreamDirect(streamUrl, tempPath, outTotalBytes, connSlotIndex, label);
        }
        ConfigureWinHttpSession(hSession, redirectPolicy);

        std::wstring finalHost, finalPath;
        INTERNET_PORT finalPort = 80;
        DWORD finalFlags = 0;
        uint64_t totalLength = 0;
        bool supportsRanges = false;
        bool triedUAFallback = false;
        bool sendRangeHeader = true;

        for (int hop = 0; hop < 12 && !m_isPaused && !m_isCanceled; hop++) {
            URL_COMPONENTS uc = { 0 };
            uc.dwStructSize = sizeof(uc);
            std::vector<wchar_t> hostName(2048, 0), urlPath(32768, 0);
            uc.lpszHostName = hostName.data();
            uc.dwHostNameLength = (DWORD)hostName.size();
            uc.lpszUrlPath = urlPath.data();
            uc.dwUrlPathLength = (DWORD)urlPath.size();
            if (!WinHttpCrackUrl(fetchUrl.c_str(), (DWORD)fetchUrl.length(), 0, &uc)) break;

            finalHost.assign(hostName.begin(), hostName.begin() + uc.dwHostNameLength);
            finalPath.assign(urlPath.begin(), urlPath.begin() + uc.dwUrlPathLength);
            finalPort = uc.nPort;
            finalFlags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;

            HINTERNET hConnect = WinHttpConnect(hSession, finalHost.c_str(), finalPort, 0);
            if (!hConnect) break;
            HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", finalPath.c_str(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, finalFlags);
            if (!hRequest) { WinHttpCloseHandle(hConnect); break; }
            ConfigureWinHttpRequest(hRequest, secFlags, redirectPolicy);

            std::wstring hdrs = BuildRequestHeaders(actualUA, fetchUrl);
            if (sendRangeHeader) hdrs += L"Range: bytes=0-0\r\n";
            WinHttpAddRequestHeaders(hRequest, hdrs.c_str(), (DWORD)hdrs.length(), WINHTTP_ADDREQ_FLAG_ADD);

            if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(hRequest, NULL)) {
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                break;
            }

            DWORD sc = 0, scSz = sizeof(sc);
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &sc, &scSz, WINHTTP_NO_HEADER_INDEX);
            if (sendRangeHeader && (sc == 416 || sc == 400 || sc == 501 || (sc == 403 && IsGoogleDomainUrl(fetchUrl)))) {
                sendRangeHeader = false;
                WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect);
                continue;
            }
            if ((sc == 403 || sc == 406) && !triedUAFallback && ShouldUseCurlFallback(fetchUrl)) {
                triedUAFallback = true;
                actualUA = L"curl/8.4.0";
                WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
                hSession = WinHttpOpen(actualUA.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
                if (!hSession) break;
                ConfigureWinHttpSession(hSession, redirectPolicy);
                continue;
            }
            if (sc == 301 || sc == 302 || sc == 303 || sc == 307 || sc == 308) {
                std::vector<wchar_t> locHeader(8192, 0);
                DWORD locSize = (DWORD)(locHeader.size() * sizeof(wchar_t));
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, locHeader.data(), &locSize, WINHTTP_NO_HEADER_INDEX)) {
                    std::vector<wchar_t> combBuf(8192, 0);
                    DWORD combLen = (DWORD)combBuf.size();
                    fetchUrl = SUCCEEDED(UrlCombineW(fetchUrl.c_str(), locHeader.data(), combBuf.data(), &combLen, 0))
                        ? std::wstring(combBuf.data()) : std::wstring(locHeader.data());
                    WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect);
                    continue;
                }
            }
            if (sc == 206) {
                wchar_t cr[128] = { 0 };
                DWORD crSz = sizeof(cr);
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX, cr, &crSz, WINHTTP_NO_HEADER_INDEX)) {
                    wchar_t* slash = wcschr(cr, L'/');
                    if (slash && slash[1] != L'*') totalLength = _wcstoui64(slash + 1, NULL, 10);
                }
                supportsRanges = (totalLength > 0);
            } else if (sc == 200) {
                wchar_t lenH[64] = { 0 }, arH[64] = { 0 };
                DWORD lSz = sizeof(lenH), aSz = sizeof(arH);
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenH, &lSz, WINHTTP_NO_HEADER_INDEX)) {
                    totalLength = _wcstoui64(lenH, NULL, 10);
                }
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_ACCEPT_RANGES, WINHTTP_HEADER_NAME_BY_INDEX, arH, &aSz, WINHTTP_NO_HEADER_INDEX) &&
                    _wcsicmp(arH, L"bytes") == 0) {
                    supportsRanges = true;
                }
            }
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            break;
        }
        if (hSession) WinHttpCloseHandle(hSession);

        if (!supportsRanges || totalLength <= 1024 * 1024 || finalHost.empty() || IsGoogleVideoUrl(fetchUrl)) {
            return DownloadSingleStreamDirect(fetchUrl, tempPath, outTotalBytes, connSlotIndex, label);
        }

        outTotalBytes = totalLength;
        {
            std::lock_guard<std::mutex> lock(m_item->connMutex);
            if (connSlotIndex < (int)m_item->connections.size()) {
                m_item->connections[connSlotIndex].endByte = totalLength - 1;
                m_item->connections[connSlotIndex].status = L"Receiving data...";
            }
        }

        HANDLE hPre = CreateFileW(tempPath.c_str(), GENERIC_WRITE | GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hPre == INVALID_HANDLE_VALUE) {
            return DownloadSingleStreamDirect(fetchUrl, tempPath, outTotalBytes, connSlotIndex, label);
        }
        DWORD dwRet = 0;
        DeviceIoControl(hPre, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &dwRet, NULL);
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)totalLength;
        SetFilePointerEx(hPre, li, NULL, FILE_BEGIN);
        SetEndOfFile(hPre);
        CloseHandle(hPre);

        int nSegs = (std::min)(maxStreams, (int)(totalLength / (512 * 1024)));
        if (nSegs < 2) nSegs = 2;

        std::vector<ConnectionInfo> subSegs;
        std::mutex subMutex;
        uint64_t chunkSz = totalLength / (uint64_t)nSegs;
        for (int i = 0; i < nSegs; i++) {
            ConnectionInfo ci;
            ci.id = i + 1;
            ci.startByte = (uint64_t)i * chunkSz;
            ci.endByte = (i == nSegs - 1) ? (totalLength - 1) : (((uint64_t)(i + 1) * chunkSz) - 1);
            ci.status = L"Connecting...";
            subSegs.push_back(ci);
        }

        std::atomic<uint64_t> aggBytes(0);
        SegmentPoolConfig pool;
        pool.segments = &subSegs;
        pool.segMutex = &subMutex;
        pool.aggBytes = &aggBytes;
        pool.initialWorkers = nSegs;
        pool.maxAllowedSegments = nSegs + (std::min)(6, nSegs);
        pool.dashTargetSlot = connSlotIndex;
        pool.enforceSpeedLimit = true;

        std::vector<std::thread> workers;
        for (int i = 0; i < nSegs; i++) {
            workers.emplace_back(&DownloadTask::RunSegmentedWorker, this, i, finalHost, finalPort, finalPath, finalFlags, tempPath, pool);
            if (i + 1 < nSegs) std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }

        uint64_t totalDl = 0;
        bool allDone = !m_isPaused && !m_isCanceled;
        for (const auto& s : subSegs) {
            totalDl += s.downloadedBytes;
            uint64_t segLen = (s.endByte >= s.startByte) ? (s.endByte - s.startByte + 1) : 0;
            if (segLen > 0 && s.downloadedBytes < segLen) allDone = false;
        }

        if (allDone && totalDl >= totalLength) {
            std::lock_guard<std::mutex> lock(m_item->connMutex);
            if (connSlotIndex < (int)m_item->connections.size()) {
                m_item->connections[connSlotIndex].downloadedBytes = totalDl;
                m_item->connections[connSlotIndex].status = L"Complete";
            }
            return true;
        }
        if (m_isPaused || m_isCanceled) {
            return false;
        }

        // Clean fallback to sequential download if CDN range segments were rejected mid-flight
        DeleteFileW(tempPath.c_str());
        if (connSlotIndex == 0) m_item->downloadedBytes = 0;
        else if (connSlotIndex == 1) m_item->audioDownloadedBytes = 0;
        return DownloadSingleStreamDirect(fetchUrl, tempPath, outTotalBytes, connSlotIndex, label);
    }

    bool DownloadSingleStreamDirect(const std::wstring& streamUrl, const std::wstring& tempPath, uint64_t& outTotalBytes, int connIndex, const std::wstring& label, uint64_t resumeOffset = 0, bool forceOffset = false) {
        std::wstring fetchUrl = IsGoogleVideoUrl(streamUrl) ? SanitizeGoogleVideoUrl(streamUrl) : streamUrl;
        if (IsGoogleDriveUrl(fetchUrl)) {
            fetchUrl = NormalizeGoogleDriveUrl(fetchUrl);
        }

        std::wstring actualUA = !m_item->userAgent.empty() ? m_item->userAgent : L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/155.0.0.0 Safari/537.36";
        HINTERNET hSession = WinHttpOpen(actualUA.c_str(),
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return false;

        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        ConfigureWinHttpSession(hSession, redirectPolicy);

        DWORD secFlags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                         SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;

        uint64_t startByte = resumeOffset;
        if (!forceOffset && startByte == 0) {
            WIN32_FILE_ATTRIBUTE_DATA fad;
            if (GetFileAttributesExW(tempPath.c_str(), GetFileExInfoStandard, &fad)) {
                startByte = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
            }
        }

        int redirectHops = 0;
        HINTERNET hConnect = NULL;
        HINTERNET hRequest = NULL;
        DWORD statusCode = 0;
        bool triedUAFallback = false;
        bool retriedWithoutRange = false;
        int retryCount = 0;

        while (redirectHops < 12 && !m_isCanceled) {
            redirectHops++;
            URL_COMPONENTS urlComp = { 0 };
            urlComp.dwStructSize = sizeof(urlComp);
            std::vector<wchar_t> hostName(2048, 0);
            std::vector<wchar_t> urlPath(32768, 0);
            urlComp.lpszHostName = hostName.data();
            urlComp.dwHostNameLength = (DWORD)hostName.size();
            urlComp.lpszUrlPath = urlPath.data();
            urlComp.dwUrlPathLength = (DWORD)urlPath.size();

            if (!WinHttpCrackUrl(fetchUrl.c_str(), (DWORD)fetchUrl.length(), 0, &urlComp)) {
                if (connIndex < (int)m_item->connections.size()) m_item->connections[connIndex].status = L"Invalid URL";
                WinHttpCloseHandle(hSession);
                return false;
            }

            hConnect = WinHttpConnect(hSession, hostName.data(), urlComp.nPort, 0);
            if (!hConnect) {
                WinHttpCloseHandle(hSession);
                return false;
            }

            DWORD flags = (urlComp.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
            hRequest = WinHttpOpenRequest(hConnect, L"GET", urlPath.data(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
            if (!hRequest) {
                WinHttpCloseHandle(hConnect);
                WinHttpCloseHandle(hSession);
                return false;
            }

            ConfigureWinHttpRequest(hRequest, secFlags, redirectPolicy);

            std::wstring browserHdrs = BuildRequestHeaders(actualUA, fetchUrl);
            if (startByte > 0) {
                wchar_t rangeHdr[64];
                swprintf_s(rangeHdr, L"Range: bytes=%llu-\r\n", startByte);
                browserHdrs += rangeHdr;
            }

            WinHttpAddRequestHeaders(hRequest, browserHdrs.c_str(), (DWORD)browserHdrs.length(), WINHTTP_ADDREQ_FLAG_ADD);

            if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(hRequest, NULL)) {
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                if (retryCount < 3 && !m_isPaused && !m_isCanceled) {
                    retryCount++;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1000 * retryCount));
                    continue;
                }
                WinHttpCloseHandle(hSession);
                return false;
            }

            statusCode = 0;
            DWORD scSize = sizeof(statusCode);
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &scSize, WINHTTP_NO_HEADER_INDEX);

            if (startByte > 0 && !retriedWithoutRange &&
                (statusCode == 416 || statusCode == 400 || (statusCode == 403 && IsGoogleDomainUrl(fetchUrl)))) {
                retriedWithoutRange = true;
                startByte = 0;
                redirectHops--;
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                continue;
            }

            // Bypass Cloudflare/WAF block when browser UA is blocked on non-browser TLS (never on Google domains)
            if ((statusCode == 403 || statusCode == 406) && !triedUAFallback && ShouldUseCurlFallback(fetchUrl)) {
                triedUAFallback = true;
                actualUA = L"curl/8.4.0";
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                WinHttpCloseHandle(hSession);
                hSession = WinHttpOpen(actualUA.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
                if (!hSession) return false;
                ConfigureWinHttpSession(hSession, redirectPolicy);
                continue;
            }

            if ((statusCode == 429 || statusCode >= 500) && retryCount < 3 && !m_isPaused && !m_isCanceled) {
                retryCount++;
                redirectHops--;
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                std::this_thread::sleep_for(std::chrono::milliseconds(1000 * retryCount));
                continue;
            }

            if (statusCode == 301 || statusCode == 302 || statusCode == 303 || statusCode == 307 || statusCode == 308) {
                std::vector<wchar_t> locHeader(8192, 0);
                DWORD locSize = (DWORD)(locHeader.size() * sizeof(wchar_t));
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, locHeader.data(), &locSize, WINHTTP_NO_HEADER_INDEX)) {
                    std::vector<wchar_t> combBuf(8192, 0);
                    DWORD combLen = (DWORD)combBuf.size();
                    if (SUCCEEDED(UrlCombineW(fetchUrl.c_str(), locHeader.data(), combBuf.data(), &combLen, 0))) {
                        fetchUrl = combBuf.data();
                    } else {
                        fetchUrl = locHeader.data();
                    }
                    WinHttpCloseHandle(hRequest);
                    WinHttpCloseHandle(hConnect);
                    continue;
                }
            }

            // Check Content-Disposition for filename
            wchar_t cdHeader[1024] = { 0 };
            DWORD cdSize = sizeof(cdHeader);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_DISPOSITION, WINHTTP_HEADER_NAME_BY_INDEX, cdHeader, &cdSize, WINHTTP_NO_HEADER_INDEX)) {
                std::wstring parsed = ExtractFilenameFromContentDisposition(cdHeader);
                if (!parsed.empty()) {
                    std::wstring sanitized = SanitizeFilename(parsed);
                    if (!m_item->audioOnly && (m_item->fileName.empty() || m_item->fileName == L"download.bin" || m_item->fileName == L"uc" || m_item->fileName.find(L'.') == std::wstring::npos)) {
                        m_item->fileName = sanitized;
                        UpdateItemCategoryFromExt(m_item.get());
                    }
                }
            }

            // Check Google Drive virus warning in HTML or reject error HTML/JSON payloads on direct media
            wchar_t ctHeader[256] = { 0 };
            DWORD ctSize = sizeof(ctHeader);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, ctHeader, &ctSize, WINHTTP_NO_HEADER_INDEX)) {
                std::wstring ct = ctHeader;
                std::transform(ct.begin(), ct.end(), ct.begin(), ::towlower);
                if (ct.find(L"text/html") != std::wstring::npos && IsGoogleDriveUrl(fetchUrl)) {
                    std::wstring nextConfirmUrl;
                    if (TryResolveGoogleDriveConfirmUrl(hRequest, fetchUrl, nextConfirmUrl)) {
                        fetchUrl = nextConfirmUrl;
                        WinHttpCloseHandle(hRequest);
                        WinHttpCloseHandle(hConnect);
                        continue;
                    }
                    if (!IsExpectedWebResponseFilename(m_item->fileName, false)) {
                        WinHttpCloseHandle(hRequest);
                        WinHttpCloseHandle(hConnect);
                        WinHttpCloseHandle(hSession);
                        if (connIndex < (int)m_item->connections.size()) {
                            m_item->connections[connIndex].status = L"Drive access/confirm error";
                        }
                        if (m_item->description.empty()) {
                            m_item->description = L"Google Drive quota exceeded, login required, or access denied";
                        }
                        return false;
                    }
                } else if (!IsGoogleDriveUrl(fetchUrl)) {
                    bool isHtml = (ct.find(L"text/html") != std::wstring::npos);
                    bool isJson = (ct.find(L"application/json") != std::wstring::npos);
                    if (isHtml) {
                        std::wstring metaUrl;
                        if (TryResolveHtmlMetaRefreshUrl(hRequest, fetchUrl, metaUrl)) {
                            fetchUrl = metaUrl;
                            WinHttpCloseHandle(hRequest);
                            WinHttpCloseHandle(hConnect);
                            continue;
                        }
                    }
                    if ((isHtml || isJson) && !IsExpectedWebResponseFilename(m_item->fileName, isJson)) {
                        WinHttpCloseHandle(hRequest);
                        WinHttpCloseHandle(hConnect);
                        WinHttpCloseHandle(hSession);
                        if (connIndex < (int)m_item->connections.size()) {
                            m_item->connections[connIndex].status = L"Invalid media response";
                        }
                        return false;
                    }
                }
            }

            break;
        }

        if (statusCode != 200 && statusCode != 206) {
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            if (connIndex < (int)m_item->connections.size()) {
                wchar_t errBuf[64];
                swprintf_s(errBuf, L"HTTP %u", statusCode);
                m_item->connections[connIndex].status = errBuf;
            }
            return false;
        }

        if (statusCode == 200 && startByte > 0) {
            // Server did not honor Range request (returned HTTP 200 instead of 206 Partial Content).
            // It is sending the entire file from byte 0!
            // We MUST reset startByte and currentDownloaded to 0 so we don't append
            // duplicate data to the end of the existing file and grow the file indefinitely!
            startByte = 0;
        }

        uint64_t totalLength = 0;
        wchar_t contentRange[128] = { 0 };
        DWORD crSize = sizeof(contentRange);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX, contentRange, &crSize, WINHTTP_NO_HEADER_INDEX)) {
            wchar_t* slash = wcschr(contentRange, L'/');
            if (slash) {
                totalLength = _wcstoui64(slash + 1, NULL, 10);
            }
        }
        if (totalLength == 0) {
            wchar_t lenHeader[64] = { 0 };
            DWORD lenSize = sizeof(lenHeader);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenHeader, &lenSize, WINHTTP_NO_HEADER_INDEX)) {
                totalLength = _wcstoui64(lenHeader, NULL, 10);
                if (statusCode == 206 && startByte > 0) {
                    totalLength += startByte;
                }
            }
        }
        if (totalLength == 0) {
            size_t clenPos = fetchUrl.find(L"clen=");
            if (clenPos != std::wstring::npos) {
                size_t valStart = clenPos + 5;
                size_t ampPos = fetchUrl.find(L'&', valStart);
                std::wstring clenStr = (ampPos != std::wstring::npos) ?
                    fetchUrl.substr(valStart, ampPos - valStart) : fetchUrl.substr(valStart);
                totalLength = _wcstoui64(clenStr.c_str(), NULL, 10);
            }
        }

        outTotalBytes = totalLength;
        if (connIndex == 0 && totalLength > 0 && m_item->totalBytes == 0) {
            m_item->totalBytes = totalLength;
        }
        if (connIndex < (int)m_item->connections.size()) {
            m_item->connections[connIndex].endByte = (totalLength > 0) ? (totalLength - 1) : 0;
            m_item->connections[connIndex].status = L"Receiving data...";
        }

        HANDLE hFile = INVALID_HANDLE_VALUE;
        for (int waitIdx = 0; waitIdx < 10; waitIdx++) {
            hFile = CreateFileW(tempPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, (startByte > 0) ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hFile != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION || m_isPaused || m_isCanceled) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (hFile == INVALID_HANDLE_VALUE) {
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return false;
        }

        // Enable NTFS sparse allocation so disk space is consumed only as data arrives
        DWORD dwReturned = 0;
        DeviceIoControl(hFile, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &dwReturned, NULL);

        if (startByte > 0) {
            LARGE_INTEGER li;
            li.QuadPart = (LONGLONG)startByte;
            SetFilePointerEx(hFile, li, NULL, FILE_BEGIN);
        } else {
            LARGE_INTEGER li;
            li.QuadPart = 0;
            SetFilePointerEx(hFile, li, NULL, FILE_BEGIN);
            SetEndOfFile(hFile); // Truncate to 0 so stale or over-allocated bytes are removed
        }

        std::vector<char> buffer(256 * 1024); // 256 KB smooth read chunks
        DWORD bytesRead = 0;
        uint64_t currentDownloaded = startByte;
        auto windowStartTime = std::chrono::steady_clock::now();
        uint64_t bytesReadInWindow = 0;

        SpeedTracker speedTracker(currentDownloaded);
        auto lastCallbackTime = std::chrono::steady_clock::now();

        while (!m_isPaused && !m_isCanceled) {
            // Speed limiting throttling
            if (m_item && m_item->speedLimitEnabled && m_item->speedLimitKBps > 0) {
                uint64_t limitBytes = (uint64_t)m_item->speedLimitKBps * 1024;
                if (limitBytes < 1024) limitBytes = 1024;

                auto now = std::chrono::steady_clock::now();
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - windowStartTime).count();

                if (elapsedMs < 1000 && bytesReadInWindow >= limitBytes) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1000 - elapsedMs));
                    windowStartTime = std::chrono::steady_clock::now();
                    bytesReadInWindow = 0;
                } else if (elapsedMs >= 1000) {
                    windowStartTime = now;
                    bytesReadInWindow = 0;
                }
            }

            // Stop if we have completed known totalLength
            if (totalLength > 0 && currentDownloaded >= totalLength) {
                break;
            }

            DWORD toRead = (DWORD)buffer.size();
            if (totalLength > 0 && currentDownloaded + toRead > totalLength) {
                toRead = (DWORD)(totalLength - currentDownloaded);
            }
            if (toRead == 0) break;

            if (!WinHttpReadData(hRequest, buffer.data(), toRead, &bytesRead) || bytesRead == 0) {
                break;
            }
            DWORD bytesWritten = 0;
            WriteFile(hFile, buffer.data(), bytesRead, &bytesWritten, NULL);
            currentDownloaded += bytesRead;
            bytesReadInWindow += bytesRead;

            if (connIndex == 0) {
                m_item->downloadedBytes = currentDownloaded;
            } else {
                m_item->audioDownloadedBytes = currentDownloaded;
            }
            {
                std::lock_guard<std::mutex> lock(m_item->connMutex);
                if (connIndex < (int)m_item->connections.size()) {
                    m_item->connections[connIndex].downloadedBytes = currentDownloaded;
                }
            }

            auto nowTime = std::chrono::steady_clock::now();
            double speedElapsed = std::chrono::duration<double>(nowTime - lastCallbackTime).count();
            if (speedElapsed >= 0.25) {
                m_item->speedBytesPerSec = speedTracker.Update(currentDownloaded);
                if (m_item->speedBytesPerSec > 1.0 && m_item->totalBytes > currentDownloaded) {
                    m_item->timeLeftSec = (double)(m_item->totalBytes - currentDownloaded) / m_item->speedBytesPerSec;
                } else {
                    m_item->timeLeftSec = 0.0;
                }
                lastCallbackTime = nowTime;
                if (m_callback) m_callback->OnProgress(m_item->id);
            }
        }

        FlushFileBuffers(hFile);
        CloseHandle(hFile);
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);

        outTotalBytes = currentDownloaded;

        {
            std::lock_guard<std::mutex> lock(m_item->connMutex);
            if (connIndex < (int)m_item->connections.size()) {
                m_item->connections[connIndex].status = (currentDownloaded > 0) ? L"Complete" : L"Error";
            }
        }
        return currentDownloaded > 0;
    }

    void RunDashDownload() {
        m_item->status = DownloadStatus::Connecting;
        if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Connecting);

        wchar_t fullFilePath[MAX_PATH];
        PathCombineW(fullFilePath, m_item->savePath.c_str(), m_item->fileName.c_str());
        SHCreateDirectoryExW(NULL, m_item->savePath.c_str(), NULL);

        std::wstring videoTemp = std::wstring(fullFilePath) + L".video.tmp";
        std::wstring audioTemp = std::wstring(fullFilePath) + L".audio.tmp";

        m_item->connections.clear();

        ConnectionInfo connV;
        connV.id = 1;
        connV.status = L"Connecting video stream...";
        m_item->connections.push_back(connV);

        ConnectionInfo connA;
        connA.id = 2;
        connA.status = L"Connecting audio stream...";
        m_item->connections.push_back(connA);

        std::atomic<bool> vDone(false), aDone(false);
        std::atomic<bool> vSuccess(false), aSuccess(false);

        int videoConns = (m_item->numConnections > 0) ? (std::min)(24, (std::max)(8, m_item->numConnections)) : 24;
        int audioConns = (std::min)(6, videoConns);

        std::thread tVideo([&]() {
            vSuccess = DownloadStreamAccelerated(m_item->url, videoTemp, m_item->totalBytes, 0, L"Video", videoConns);
            vDone = true;
        });

        std::thread tAudio([&]() {
            aSuccess = DownloadStreamAccelerated(m_item->audioUrl, audioTemp, m_item->audioTotalBytes, 1, L"Audio", audioConns);
            aDone = true;
        });

        m_item->status = DownloadStatus::Downloading;
        if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);

        SpeedTracker speedTracker(m_item->downloadedBytes + m_item->audioDownloadedBytes);

        while (m_isRunning && !m_isPaused && !m_isCanceled && (!vDone || !aDone)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));

            uint64_t currentDownloaded = m_item->downloadedBytes + m_item->audioDownloadedBytes;
            m_item->speedBytesPerSec = speedTracker.Update(currentDownloaded);
            uint64_t totalCombined = m_item->GetCombinedTotalBytes();
            if (m_item->speedBytesPerSec > 1.0 && totalCombined > currentDownloaded) {
                m_item->timeLeftSec = (double)(totalCombined - currentDownloaded) / m_item->speedBytesPerSec;
            } else {
                m_item->timeLeftSec = 0.0;
            }

            if (m_callback) m_callback->OnProgress(m_item->id);
        }

        if (tVideo.joinable()) tVideo.join();
        if (tAudio.joinable()) tAudio.join();

        if (m_isPaused) {
            m_item->status = DownloadStatus::Paused;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Paused);
            m_isRunning = false;
            return;
        }
        if (m_isCanceled) {
            m_item->status = DownloadStatus::Canceled;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Canceled);
            m_isRunning = false;
            return;
        }

        bool hasFallbackPage = (!m_item->referer.empty() && IsFallbackExtractablePageUrl(m_item->referer));
        if (!vSuccess || !aSuccess || !FileExistsAndNonEmpty(audioTemp)) {
            if (hasFallbackPage) {
                DeleteFileW(videoTemp.c_str());
                DeleteFileW(audioTemp.c_str());
                m_item->isDash = false;
                m_item->audioUrl.clear();
                RunYtDlpDownload(m_item->referer);
                return;
            }
            if (!vSuccess) {
                DeleteFileW(videoTemp.c_str());
                DeleteFileW(audioTemp.c_str());
                m_item->status = DownloadStatus::Error;
                if (m_callback) m_callback->OnFinished(m_item->id, false, L"Failed to download video stream");
                m_isRunning = false;
                return;
            }
        }

        // Muxing Phase (DASH audio + video merge)
        m_item->isMerging = true;
        m_item->connections[0].status = L"Merging audio and video (DASH)...";
        m_item->connections[1].status = L"Merging audio and video (DASH)...";
        if (m_callback) {
            m_callback->OnProgress(m_item->id);
            m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);
        }

        bool mergeOk = MergeDashStreams(videoTemp, audioTemp, fullFilePath, !hasFallbackPage);
        if (!mergeOk && hasFallbackPage) {
            m_item->isMerging = false;
            DeleteFileW(videoTemp.c_str());
            DeleteFileW(audioTemp.c_str());
            m_item->isDash = false;
            m_item->audioUrl.clear();
            RunYtDlpDownload(m_item->referer);
            return;
        }

        m_item->isMerging = false;
        if (mergeOk) {
            uint64_t mergedSz = 0;
            if (FileExistsAndNonEmpty(fullFilePath, &mergedSz)) {
                m_item->totalBytes = mergedSz;
                m_item->downloadedBytes = mergedSz;
                m_item->audioTotalBytes = 0;
                m_item->audioDownloadedBytes = 0;
                m_item->isDash = false;
            }
            m_item->status = DownloadStatus::Complete;
            m_item->connections[0].status = L"Complete";
            m_item->connections[1].status = L"Complete";
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnFinished(m_item->id, true, L"");
            }
        } else {
            m_item->status = DownloadStatus::Error;
            if (m_callback) m_callback->OnFinished(m_item->id, false, L"Failed to merge audio and video");
        }
        m_isRunning = false;
    }

    bool RunHiddenProcessWait(const std::wstring& cmd, DWORD timeoutMs = 300000) {
        STARTUPINFOW si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = { 0 };
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(0);

        if (!CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            return false;
        }
        m_hChildProcess = pi.hProcess;

        DWORD elapsed = 0;
        DWORD exitCode = 1;
        while (elapsed < timeoutMs && !m_isPaused && !m_isCanceled) {
            DWORD waitRes = WaitForSingleObject(pi.hProcess, 250);
            if (waitRes == WAIT_OBJECT_0) {
                GetExitCodeProcess(pi.hProcess, &exitCode);
                break;
            }
            elapsed += 250;
        }
        if (m_isPaused || m_isCanceled) {
            TerminateProcess(pi.hProcess, 1);
            exitCode = 1;
        }
        m_hChildProcess = NULL;
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return exitCode == 0;
    }

    static bool FileExistsAndNonEmpty(const std::wstring& path, uint64_t* outSize = nullptr) {
        HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hFile == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz = { 0 };
        GetFileSizeEx(hFile, &sz);
        CloseHandle(hFile);
        if (outSize) *outSize = (uint64_t)sz.QuadPart;
        return sz.QuadPart > 256;
    }

    bool ConvertStreamToAudioFile(const std::wstring& inputPath, const std::wstring& outputPath, const std::wstring& audioFormat, const std::wstring& audioBitrate) {
        std::wstring fmt = NormalizeAudioFormat(audioFormat);
        std::wstring br = (audioBitrate == L"128" || audioBitrate == L"192" || audioBitrate == L"256" || audioBitrate == L"320") ? audioBitrate : L"320";
        std::wstring ffmpeg = LocateFfmpeg();

        auto runFfmpeg = [&](const std::wstring& codecArgs) -> bool {
            std::wstring cmd = L"\"" + ffmpeg + L"\" -y -i \"" + inputPath + L"\" " + codecArgs + L" \"" + outputPath + L"\"";
            return RunHiddenProcessWait(cmd, 300000) && FileExistsAndNonEmpty(outputPath);
        };

        if (fmt == L"mp3") {
            std::wstring qArgs = (audioBitrate == L"0") ? L"-q:a 0" : (L"-b:a " + br + L"k");
            return runFfmpeg(L"-vn -c:a libmp3lame " + qArgs + L" -id3v2_version 3");
        } else if (fmt == L"m4a") {
            if (runFfmpeg(L"-vn -c:a copy -movflags +faststart")) return true;
            return runFfmpeg(L"-vn -c:a aac -b:a " + br + L"k -movflags +faststart");
        } else if (fmt == L"aac") {
            return runFfmpeg(L"-vn -c:a aac -b:a " + br + L"k");
        } else if (fmt == L"wav") {
            return runFfmpeg(L"-vn -c:a pcm_s16le");
        } else if (fmt == L"flac") {
            return runFfmpeg(L"-vn -c:a flac");
        } else if (fmt == L"ogg") {
            return runFfmpeg(L"-vn -c:a libvorbis -q:a 6");
        } else if (fmt == L"opus") {
            std::wstring opusBr = (br == L"320") ? L"192" : br;
            return runFfmpeg(L"-vn -c:a libopus -b:a " + opusBr + L"k");
        } else {
            // original: remux audio cleanly without video stream if possible
            if (runFfmpeg(L"-vn -c:a copy")) return true;
            return CopyFileW(inputPath.c_str(), outputPath.c_str(), FALSE) && FileExistsAndNonEmpty(outputPath);
        }
    }

    void RunLocalAudioExtraction(const std::wstring& sourcePath) {
        m_item->category = L"Music";
        m_item->status = DownloadStatus::Downloading;
        m_item->resumeCapable = false;
        m_item->connections.clear();
        ConnectionInfo conn;
        conn.id = 1;
        std::wstring fmt = NormalizeAudioFormat(m_item->audioFormat);
        std::wstring fmtUpper = fmt;
        std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::towupper);
        conn.status = L"Extracting " + fmtUpper + L" audio...";
        m_item->connections.push_back(conn);

        if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);

        uint64_t srcSize = 0;
        if (!FileExistsAndNonEmpty(sourcePath, &srcSize)) {
            m_item->status = DownloadStatus::Error;
            m_item->description = L"Source media file not found";
            if (m_callback) m_callback->OnFinished(m_item->id, false, m_item->description);
            m_isRunning = false;
            return;
        }
        m_item->totalBytes = srcSize;

        SHCreateDirectoryExW(NULL, m_item->savePath.c_str(), NULL);
        std::wstring outExt = GetAudioOutputExtension(fmt);
        std::wstring baseName = StripKnownMediaExtension(SanitizeFilename(m_item->fileName));
        if (IsGenericMediaFilename(baseName)) {
            wchar_t* srcFn = PathFindFileNameW(sourcePath.c_str());
            baseName = StripKnownMediaExtension(SanitizeFilename(srcFn ? srcFn : L"audio"));
        }
        m_item->fileName = baseName + L"." + outExt;

        wchar_t fullOut[MAX_PATH];
        PathCombineW(fullOut, m_item->savePath.c_str(), m_item->fileName.c_str());

        m_item->isMerging = true;
        m_item->muxStatus = L"Extracting " + fmtUpper + L" audio...";
        m_item->connections[0].status = m_item->muxStatus;
        if (m_callback) {
            m_callback->OnProgress(m_item->id);
            m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);
        }

        bool ok = ConvertStreamToAudioFile(sourcePath, fullOut, fmt, m_item->audioBitrate);
        m_item->isMerging = false;
        m_item->muxStatus.clear();

        if (m_isPaused) {
            m_item->status = DownloadStatus::Paused;
            m_item->connections[0].status = L"Paused";
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Paused);
        } else if (m_isCanceled) {
            m_item->status = DownloadStatus::Canceled;
            m_item->connections[0].status = L"Canceled";
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Canceled);
        } else if (ok) {
            uint64_t finalSize = 0;
            FileExistsAndNonEmpty(fullOut, &finalSize);
            m_item->totalBytes = finalSize;
            m_item->downloadedBytes = finalSize;
            m_item->connections[0].downloadedBytes = finalSize;
            m_item->connections[0].endByte = finalSize > 0 ? finalSize - 1 : 0;
            m_item->connections[0].status = L"Complete";
            m_item->status = DownloadStatus::Complete;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnFinished(m_item->id, true, L"");
            }
        } else {
            m_item->status = DownloadStatus::Error;
            m_item->description = L"Audio extraction failed (verify ffmpeg is available)";
            m_item->connections[0].status = L"Error";
            if (m_callback) m_callback->OnFinished(m_item->id, false, m_item->description);
        }
        m_isRunning = false;
    }

    void RunAudioDirectDownload() {
        m_item->category = L"Music";
        m_item->isDash = false; // Single-stream download for audio-only mode
        m_item->status = DownloadStatus::Connecting;
        if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Connecting);

        std::wstring streamUrl = !m_item->audioUrl.empty() ? m_item->audioUrl : m_item->url;
        std::wstring fmt = NormalizeAudioFormat(m_item->audioFormat);
        std::wstring srcExt = DetectExtensionFromUrlOrMime(streamUrl);
        std::wstring outExt = (fmt == L"original" && !srcExt.empty()) ? srcExt : GetAudioOutputExtension(fmt);

        std::wstring baseName = StripKnownMediaExtension(SanitizeFilename(m_item->fileName));
        if (IsGenericMediaFilename(baseName)) {
            baseName = L"audio";
        }
        m_item->fileName = baseName + L"." + outExt;

        SHCreateDirectoryExW(NULL, m_item->savePath.c_str(), NULL);
        wchar_t fullFilePath[MAX_PATH];
        PathCombineW(fullFilePath, m_item->savePath.c_str(), m_item->fileName.c_str());

        std::wstring tempPath = std::wstring(fullFilePath) + L".audio_src.tmp";

        m_item->connections.clear();
        ConnectionInfo conn;
        conn.id = 1;
        conn.status = L"Connecting audio stream...";
        m_item->connections.push_back(conn);

        m_item->status = DownloadStatus::Downloading;
        if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);

        uint64_t dlTotal = 0;
        int audioConns = (m_item->numConnections > 0) ? (std::min)(8, (std::max)(2, m_item->numConnections)) : 8;
        bool dlOk = DownloadStreamAccelerated(streamUrl, tempPath, dlTotal, 0, L"Audio", audioConns);

        if (m_isPaused) {
            m_item->status = DownloadStatus::Paused;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Paused);
            m_isRunning = false;
            return;
        }
        if (m_isCanceled) {
            DeleteFileW(tempPath.c_str());
            m_item->status = DownloadStatus::Canceled;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Canceled);
            m_isRunning = false;
            return;
        }

        // If direct CDN audio stream failed/expired and we have a supported web page referer (e.g. Facebook), fallback to yt-dlp
        if (!dlOk) {
            DeleteFileW(tempPath.c_str());
            if (!m_item->referer.empty() && IsFallbackExtractablePageUrl(m_item->referer)) {
                RunYtDlpDownload(m_item->referer);
                return;
            }
            m_item->status = DownloadStatus::Error;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) m_callback->OnFinished(m_item->id, false, L"Failed to download audio stream");
            m_isRunning = false;
            return;
        }

        bool convOk = false;
        // Skip re-encoding if already in the target audio format (except DASH m4a which benefits from faststart remux)
        if ((fmt == L"original" && !srcExt.empty() && srcExt != L"mp4") ||
            (!srcExt.empty() && srcExt == outExt && (srcExt == L"mp3" || srcExt == L"wav" || srcExt == L"flac" || srcExt == L"ogg" || srcExt == L"opus"))) {
            convOk = (MoveFileExW(tempPath.c_str(), fullFilePath, MOVEFILE_REPLACE_EXISTING) != FALSE);
        } else {
            std::wstring fmtUpper = outExt;
            std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::towupper);
            m_item->isMerging = true;
            m_item->muxStatus = L"Converting to " + fmtUpper + L" audio...";
            m_item->connections[0].status = m_item->muxStatus;
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);
            }

            convOk = ConvertStreamToAudioFile(tempPath, fullFilePath, fmt, m_item->audioBitrate);
            m_item->isMerging = false;
            m_item->muxStatus.clear();

            if (convOk) {
                DeleteFileW(tempPath.c_str());
            } else if (fmt == L"original") {
                convOk = (MoveFileExW(tempPath.c_str(), fullFilePath, MOVEFILE_REPLACE_EXISTING) != FALSE);
            } else {
                DeleteFileW(tempPath.c_str());
            }
        }

        if (m_isPaused) {
            m_item->status = DownloadStatus::Paused;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Paused);
        } else if (m_isCanceled) {
            m_item->status = DownloadStatus::Canceled;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Canceled);
        } else if (convOk) {
            uint64_t finalSz = 0;
            FileExistsAndNonEmpty(fullFilePath, &finalSz);
            if (finalSz > 0) {
                m_item->totalBytes = finalSz;
                m_item->downloadedBytes = finalSz;
            }
            m_item->status = DownloadStatus::Complete;
            m_item->connections[0].status = L"Complete";
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnFinished(m_item->id, true, L"");
            }
        } else {
            m_item->status = DownloadStatus::Error;
            m_item->description = L"Failed to convert audio stream";
            if (m_callback) m_callback->OnFinished(m_item->id, false, m_item->description);
        }
        m_isRunning = false;
    }

    void RunYtDlpDownload(const std::wstring& videoUrl) {
        bool audioMode = m_item->audioOnly;
        std::wstring fmt = NormalizeAudioFormat(m_item->audioFormat);
        std::wstring outAudioExt = GetAudioOutputExtension(fmt);
        if (audioMode) {
            m_item->category = L"Music";
        }

        m_item->status = DownloadStatus::Downloading;
        if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);

        m_item->connections.clear();
        ConnectionInfo conn;
        conn.id = 1;
        conn.status = audioMode ? L"Connecting (Audio Extractor)..." : L"Connecting (DASH Video+Audio)...";
        m_item->connections.push_back(conn);

        FILETIME ftStart = { 0, 0 };
        GetSystemTimeAsFileTime(&ftStart);

        wchar_t fullOut[MAX_PATH];
        std::wstring outTemplate;
        if (IsGenericMediaFilename(m_item->fileName)) {
            wchar_t tpl[MAX_PATH];
            PathCombineW(tpl, m_item->savePath.c_str(), L"%(title)s.%(ext)s");
            outTemplate = tpl;
            PathCombineW(fullOut, m_item->savePath.c_str(), audioMode ? (L"audio." + outAudioExt).c_str() : L"video.mp4");
        } else {
            std::wstring fn = SanitizeFilename(m_item->fileName);
            if (audioMode) {
                std::wstring base = StripKnownMediaExtension(fn);
                if (base.empty()) base = L"audio";
                wchar_t tpl[MAX_PATH];
                PathCombineW(tpl, m_item->savePath.c_str(), (base + L".%(ext)s").c_str());
                outTemplate = tpl;
                std::wstring expectedName = (fmt == L"original") ? base : (base + L"." + outAudioExt);
                m_item->fileName = expectedName;
                PathCombineW(fullOut, m_item->savePath.c_str(), expectedName.c_str());
            } else {
                std::wstring lower = fn;
                std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
                if (lower.find(L".mp4") == std::wstring::npos && lower.find(L".mkv") == std::wstring::npos && lower.find(L".webm") == std::wstring::npos) {
                    fn += L".mp4";
                }
                wchar_t tpl[MAX_PATH];
                PathCombineW(tpl, m_item->savePath.c_str(), fn.c_str());
                outTemplate = tpl;
                wcscpy_s(fullOut, tpl);
            }
        }
        SHCreateDirectoryExW(NULL, m_item->savePath.c_str(), NULL);

        if (LocateFfmpegIfExists().empty()) {
            m_item->connections[0].status = L"Downloading ffmpeg component (first-time setup)...";
            if (m_callback) m_callback->OnProgress(m_item->id);
        }
        std::wstring ffmpeg = LocateFfmpeg();
        std::wstring ffmpegDir;
        if (ffmpeg.find(L'\\') != std::wstring::npos) {
            wchar_t fDir[MAX_PATH];
            wcscpy_s(fDir, ffmpeg.c_str());
            PathRemoveFileSpecW(fDir);
            ffmpegDir = fDir;
        }
        std::wstring ffmpegArg = !ffmpegDir.empty() ? (L" --ffmpeg-location \"" + ffmpegDir + L"\"") : L"";

        m_item->connections[0].status = L"Preparing extractor (yt-dlp)...";
        if (m_callback) m_callback->OnProgress(m_item->id);
        std::wstring ytdlp = LocateYtDlp();
        std::wstring toolPrefix = !ytdlp.empty() ? (L"\"" + ytdlp + L"\"") : L"yt-dlp";
        m_item->connections[0].status = audioMode ? L"Connecting (Audio Extractor)..." : L"Connecting (DASH Video+Audio)...";
        if (m_callback) m_callback->OnProgress(m_item->id);
        std::wstring extraHdrs;
        if (!m_item->userAgent.empty()) {
            extraHdrs += L" --user-agent \"" + m_item->userAgent + L"\"";
        }
        if (!m_item->referer.empty() && !IsYouTubeWatchUrl(videoUrl)) {
            extraHdrs += L" --referer \"" + m_item->referer + L"\"";
        } else if (IsYouTubeWatchUrl(videoUrl)) {
            extraHdrs += L" --referer \"https://www.youtube.com/\"";
        }

        std::wstring cookieTempFile;
        if (!IsYouTubeWatchUrl(videoUrl) && !m_item->cookies.empty()) {
            cookieTempFile = WriteNetscapeCookiesTempFile(m_item->cookies, videoUrl, m_item->id);
            if (!cookieTempFile.empty()) {
                extraHdrs += L" --cookies \"" + cookieTempFile + L"\"";
            }
        }

        int ytdlpConns = (m_item->numConnections > 0) ? (std::min)(12, (std::max)(8, m_item->numConnections)) : 12;
        std::wstring perfArgs = L" -c -N " + std::to_wstring(ytdlpConns) + L" --buffer-size 512K --retries 10 --fragment-retries 10";
        if (IsYouTubeWatchUrl(videoUrl) || IsGoogleVideoUrl(videoUrl)) {
            perfArgs += L" --http-chunk-size 10M";
        }

        std::wstring cmd;
        if (audioMode) {
            std::wstring fmtFilter;
            if (fmt == L"m4a") {
                fmtFilter = L"bestaudio[ext=m4a]/bestaudio/best";
            } else if (fmt == L"opus") {
                fmtFilter = L"bestaudio[ext=webm]/bestaudio/best";
            } else {
                fmtFilter = L"bestaudio/best";
            }

            std::wstring ytdlpAudioFmt = (fmt == L"ogg") ? L"vorbis" : (fmt == L"original" ? L"best" : fmt);
            std::wstring br = m_item->audioBitrate;
            std::wstring qualArg = (br == L"128" || br == L"192" || br == L"256" || br == L"320") ? (br + L"K") : L"0";

            cmd = toolPrefix + L" --newline --no-colors --windows-filenames --no-playlist" + ffmpegArg + perfArgs +
                L" -f \"" + fmtFilter + L"\" -x --audio-format " + ytdlpAudioFmt + L" --audio-quality " + qualArg +
                L" --embed-metadata" + extraHdrs + L" -o \"" + outTemplate + L"\" \"" + videoUrl + L"\"";
        } else {
            std::wstring fmtFilter;
            if (m_item->qualityHeight > 0) {
                fmtFilter = L"bv*[height<=" + std::to_wstring(m_item->qualityHeight) + L"]+ba/b[height<=" + std::to_wstring(m_item->qualityHeight) + L"]/bv*+ba/b";
            } else {
                fmtFilter = L"bv*+ba/b";
            }
            cmd = toolPrefix + L" --newline --no-colors --windows-filenames --no-playlist" + ffmpegArg + perfArgs +
                L" -f \"" + fmtFilter + L"\" -S \"res,vcodec:h264,acodec:m4a\" --merge-output-format mp4" + extraHdrs + L" -o \"" +
                outTemplate + L"\" \"" + videoUrl + L"\"";
        }

        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
        HANDLE hReadPipe, hWritePipe;
        if (!CreatePipe(&hReadPipe, &hWritePipe, &sa, 0)) {
            if (!cookieTempFile.empty()) DeleteFileW(cookieTempFile.c_str());
            m_item->status = DownloadStatus::Error;
            if (m_callback) m_callback->OnFinished(m_item->id, false, L"Failed to create execution pipe");
            m_isRunning = false;
            return;
        }
        SetHandleInformation(hReadPipe, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = hWritePipe;
        si.hStdError = hWritePipe;
        PROCESS_INFORMATION pi = { 0 };

        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(0);

        if (!CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(hWritePipe);
            CloseHandle(hReadPipe);
            if (!cookieTempFile.empty()) DeleteFileW(cookieTempFile.c_str());
            m_item->status = DownloadStatus::Error;
            if (m_callback) m_callback->OnFinished(m_item->id, false, L"Failed to launch yt-dlp downloader");
            m_isRunning = false;
            return;
        }
        CloseHandle(hWritePipe);
        m_hChildProcess = pi.hProcess;

        char buffer[1024];
        DWORD bytesRead = 0;
        std::string lineBuf;
        std::wstring lastErrorLine;

        auto updateDestFromUtf8 = [&](const std::string& dest) {
            std::wstring wdest = Utf8ToWideStr(dest);
            if (!wdest.empty() && wdest.length() < MAX_PATH) {
                wcscpy_s(fullOut, wdest.c_str());
                wchar_t* pfn = PathFindFileNameW(fullOut);
                if (pfn && wcslen(pfn) > 0) m_item->fileName = pfn;
            }
        };

        while (!m_isPaused && !m_isCanceled && ReadFile(hReadPipe, buffer, sizeof(buffer) - 1, &bytesRead, NULL) && bytesRead > 0) {
            buffer[bytesRead] = 0;
            lineBuf += buffer;

            size_t newline;
            while ((newline = lineBuf.find('\n')) != std::string::npos) {
                std::string line = lineBuf.substr(0, newline);
                lineBuf.erase(0, newline + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();

                if (line.find("ERROR:") != std::string::npos) {
                    lastErrorLine = Utf8ToWideStr(line);
                }

                if (line.find("[download] Destination: ") != std::string::npos) {
                    std::string dest = line.substr(line.find("[download] Destination: ") + 24);
                    updateDestFromUtf8(dest);
                } else if (line.find("[ExtractAudio] Destination: ") != std::string::npos) {
                    std::string dest = line.substr(line.find("[ExtractAudio] Destination: ") + 28);
                    updateDestFromUtf8(dest);
                    m_item->isMerging = true;
                    std::wstring fmtUpper = outAudioExt;
                    std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::towupper);
                    m_item->muxStatus = L"Converting to " + fmtUpper + L" audio...";
                    if (!m_item->connections.empty()) {
                        m_item->connections[0].status = m_item->muxStatus;
                    }
                } else if (line.find("[Merger] Merging formats into \"") != std::string::npos) {
                    size_t q1 = line.find('"');
                    size_t q2 = line.rfind('"');
                    if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1) {
                        updateDestFromUtf8(line.substr(q1 + 1, q2 - q1 - 1));
                    }
                }

                if (line.find("[download]") != std::string::npos) {
                    size_t pctPos = line.find('%');
                    if (pctPos != std::string::npos) {
                        size_t start = line.rfind(' ', pctPos - 1);
                        if (start != std::string::npos) {
                            double pct = atof(line.c_str() + start + 1);
                            size_t ofPos = line.find("of", pctPos);
                            if (ofPos != std::string::npos) {
                                size_t atPos = line.find("at", ofPos);
                                if (atPos != std::string::npos) {
                                    std::string szToken = line.substr(ofPos + 2, atPos - (ofPos + 2));
                                    while (!szToken.empty() && (szToken.front() == ' ' || szToken.front() == '~')) szToken.erase(szToken.begin());
                                    while (!szToken.empty() && szToken.back() == ' ') szToken.pop_back();
                                    double szVal = atof(szToken.c_str());
                                    uint64_t mult = 1;
                                    if (szToken.find("GiB") != std::string::npos || szToken.find("GB") != std::string::npos) mult = 1024ULL * 1024ULL * 1024ULL;
                                    else if (szToken.find("MiB") != std::string::npos || szToken.find("MB") != std::string::npos) mult = 1024ULL * 1024ULL;
                                    else if (szToken.find("KiB") != std::string::npos || szToken.find("KB") != std::string::npos) mult = 1024ULL;
                                    if (szVal > 0) {
                                        m_item->totalBytes = (uint64_t)(szVal * mult);
                                        m_item->downloadedBytes = (uint64_t)((pct / 100.0) * m_item->totalBytes);
                                    }
                                }
                            }
                        }
                    }
                    size_t atPos = line.find("at ");
                    if (atPos != std::string::npos) {
                        size_t etaPos = line.find("ETA", atPos);
                        std::string spdToken = (etaPos != std::string::npos) ?
                            line.substr(atPos + 3, etaPos - (atPos + 3)) : line.substr(atPos + 3);
                        while (!spdToken.empty() && spdToken.front() == ' ') spdToken.erase(spdToken.begin());
                        while (!spdToken.empty() && spdToken.back() == ' ') spdToken.pop_back();
                        double spdVal = atof(spdToken.c_str());
                        uint64_t mult = 1;
                        if (spdToken.find("GiB") != std::string::npos || spdToken.find("GB") != std::string::npos) mult = 1024ULL * 1024ULL * 1024ULL;
                        else if (spdToken.find("MiB") != std::string::npos || spdToken.find("MB") != std::string::npos) mult = 1024ULL * 1024ULL;
                        else if (spdToken.find("KiB") != std::string::npos || spdToken.find("KB") != std::string::npos) mult = 1024ULL;
                        if (spdVal > 0) m_item->speedBytesPerSec = spdVal * mult;
                    }
                    size_t etaPos = line.find("ETA ");
                    if (etaPos != std::string::npos) {
                        std::string etaStr = line.substr(etaPos + 4);
                        int m = 0, s = 0;
                        if (sscanf_s(etaStr.c_str(), "%d:%d", &m, &s) == 2) {
                            m_item->timeLeftSec = m * 60 + s;
                        }
                    }
                    if (!m_item->connections.empty()) {
                        m_item->connections[0].downloadedBytes = m_item->downloadedBytes;
                        m_item->connections[0].endByte = m_item->totalBytes > 0 ? m_item->totalBytes - 1 : 0;
                        m_item->connections[0].status = L"Receiving data...";
                    }
                } else if (line.find("[ExtractAudio]") != std::string::npos) {
                    m_item->isMerging = true;
                    std::wstring fmtUpper = outAudioExt;
                    std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::towupper);
                    m_item->muxStatus = L"Converting to " + fmtUpper + L" audio...";
                    if (!m_item->connections.empty()) {
                        m_item->connections[0].status = m_item->muxStatus;
                    }
                } else if (line.find("[Merger]") != std::string::npos || line.find("Merging") != std::string::npos) {
                    m_item->isMerging = true;
                    m_item->muxStatus = L"Merging audio and video (DASH)...";
                    if (!m_item->connections.empty()) {
                        m_item->connections[0].status = m_item->muxStatus;
                    }
                }
                if (m_callback) m_callback->OnProgress(m_item->id);
            }
        }
        CloseHandle(hReadPipe);
        DWORD exitCode = 0;
        if (pi.hProcess) {
            WaitForSingleObject(pi.hProcess, 1000);
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(pi.hProcess);
        }
        if (pi.hThread) {
            CloseHandle(pi.hThread);
        }
        m_hChildProcess = NULL;
        if (!cookieTempFile.empty()) {
            DeleteFileW(cookieTempFile.c_str());
        }

        if (m_isPaused) {
            m_item->isMerging = false;
            m_item->muxStatus.clear();
            m_item->status = DownloadStatus::Paused;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (!m_item->connections.empty()) m_item->connections[0].status = L"Paused";
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Paused);
            m_isRunning = false;
            return;
        }
        if (m_isCanceled) {
            m_item->isMerging = false;
            m_item->muxStatus.clear();
            m_item->status = DownloadStatus::Canceled;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (!m_item->connections.empty()) m_item->connections[0].status = L"Canceled";
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Canceled);
            m_isRunning = false;
            return;
        }

        m_item->isMerging = false;
        m_item->muxStatus.clear();
        if (exitCode == 0) {
            uint64_t finalSz = 0;
            if (FileExistsAndNonEmpty(fullOut, &finalSz)) {
                m_item->totalBytes = finalSz;
                m_item->downloadedBytes = finalSz;
            } else {
                WIN32_FIND_DATAW ffd;
                wchar_t searchPattern[MAX_PATH];
                std::wstring glob = audioMode ? ((fmt == L"original") ? L"*.*" : (L"*." + outAudioExt)) : L"*.mp4";
                PathCombineW(searchPattern, m_item->savePath.c_str(), glob.c_str());
                HANDLE hFind = FindFirstFileW(searchPattern, &ffd);
                if (hFind != INVALID_HANDLE_VALUE) {
                    FILETIME latestTime = ftStart;
                    std::wstring bestFile;
                    uint64_t bestSize = 0;
                    do {
                        if (!(ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                            std::wstring candExt = PathFindExtensionW(ffd.cFileName);
                            std::transform(candExt.begin(), candExt.end(), candExt.begin(), ::towlower);
                            if (audioMode && fmt == L"original" && !IsAudioExtension(candExt) && candExt != L".webm") {
                                continue;
                            }
                            if (CompareFileTime(&ffd.ftLastWriteTime, &latestTime) >= 0) {
                                latestTime = ffd.ftLastWriteTime;
                                bestFile = ffd.cFileName;
                                ULARGE_INTEGER ul;
                                ul.LowPart = ffd.nFileSizeLow;
                                ul.HighPart = ffd.nFileSizeHigh;
                                bestSize = ul.QuadPart;
                            }
                        }
                    } while (FindNextFileW(hFind, &ffd));
                    FindClose(hFind);
                    if (!bestFile.empty() && bestSize > 256) {
                        m_item->fileName = bestFile;
                        PathCombineW(fullOut, m_item->savePath.c_str(), bestFile.c_str());
                        m_item->totalBytes = bestSize;
                        m_item->downloadedBytes = bestSize;
                    }
                }
            }
            UpdateItemCategoryFromExt(m_item.get());
            m_item->status = DownloadStatus::Complete;
            if (!m_item->connections.empty()) {
                m_item->connections[0].status = L"Complete";
                m_item->connections[0].downloadedBytes = m_item->downloadedBytes;
            }
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnFinished(m_item->id, true, L"");
            }
        } else {
            m_item->status = DownloadStatus::Error;
            std::wstring errText = !lastErrorLine.empty() ? lastErrorLine : (audioMode ? L"Audio download failed" : L"Video download failed");
            m_item->description = errText;
            if (m_callback) m_callback->OnFinished(m_item->id, false, errText);
        }
        m_isRunning = false;
    }

    void Run() {
        if (!m_item) return;

        if (m_item->url.rfind(L"localfile://", 0) == 0) {
            RunLocalAudioExtraction(m_item->url.substr(12));
            return;
        }

        if (IsGoogleVideoUrl(m_item->url)) {
            m_item->url = SanitizeGoogleVideoUrl(m_item->url);
        }
        if (IsGoogleVideoUrl(m_item->audioUrl)) {
            m_item->audioUrl = SanitizeGoogleVideoUrl(m_item->audioUrl);
        }

        std::wstring youtubePage;
        if (IsYouTubeWatchUrl(m_item->url)) {
            youtubePage = m_item->url;
        } else if (IsYouTubeWatchUrl(m_item->referer)) {
            youtubePage = m_item->referer;
        } else if ((IsGoogleVideoUrl(m_item->url) || m_item->isDash) && !m_item->referer.empty() && m_item->referer.find(L"youtube.com") != std::wstring::npos) {
            youtubePage = m_item->referer;
        }

        // YouTube page URL (or sniffed googlevideo tied to a watch page) must go through yt-dlp.
        // Sniffed UMP/SABR segments are ~30KB init packets, not full videos.
        if (!youtubePage.empty()) {
            RunYtDlpDownload(youtubePage);
            return;
        }

        // Audio-only downloads: extract/convert audio via yt-dlp (web pages) or direct stream + ffmpeg
        if (m_item->audioOnly) {
            if (IsWebVideoPageUrl(m_item->url)) {
                RunYtDlpDownload(m_item->url);
                return;
            }
            RunAudioDirectDownload();
            return;
        }

        // 1. DASH stream: Audio + Video separate streams (Facebook, etc.)
        if (m_item->isDash && !m_item->audioUrl.empty()) {
            RunDashDownload();
            return;
        }

        // 2. Direct googlevideo without a watch-page referer
        if (IsGoogleVideoUrl(m_item->url)) {
            if (!m_item->audioUrl.empty()) {
                RunDashDownload();
                return;
            }
        }

        // 3. Other web video pages
        if (IsWebVideoPageUrl(m_item->url)) {
            RunYtDlpDownload(m_item->url);
            return;
        }

        if (IsGoogleDriveUrl(m_item->url)) {
            m_item->url = NormalizeGoogleDriveUrl(m_item->url);
        }

        m_item->status = DownloadStatus::Connecting;
        if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Connecting);

        std::wstring actualUA = !m_item->userAgent.empty() ? m_item->userAgent : L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/155.0.0.0 Safari/537.36";

        HINTERNET hSession = WinHttpOpen(actualUA.c_str(),
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);

        if (!hSession) {
            m_item->status = DownloadStatus::Error;
            if (m_callback) m_callback->OnFinished(m_item->id, false, L"Failed to initialize WinHTTP");
            m_isRunning = false;
            return;
        }

        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        ConfigureWinHttpSession(hSession, redirectPolicy);

        DWORD secFlags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                         SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                         SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;

        std::wstring fetchUrl = m_item->url;
        std::wstring finalHost = L"";
        std::wstring finalPath = L"";
        INTERNET_PORT finalPort = 80;
        DWORD finalFlags = 0;
        uint64_t totalLength = 0;
        bool supportsRanges = false;

        int redirectHops = 0;
        const int maxHops = 12;
        bool probeFinished = false;
        bool triedUAFallback = false;
        bool triedOriginalUrl = false;
        bool sendRangeHeader = true;
        int probeRetries = 0;

        while (redirectHops < maxHops && !m_isCanceled) {
            redirectHops++;
            URL_COMPONENTS urlComp = { 0 };
            urlComp.dwStructSize = sizeof(urlComp);
            std::vector<wchar_t> hostName(2048, 0);
            std::vector<wchar_t> urlPath(32768, 0);
            urlComp.lpszHostName = hostName.data();
            urlComp.dwHostNameLength = (DWORD)hostName.size();
            urlComp.lpszUrlPath = urlPath.data();
            urlComp.dwUrlPathLength = (DWORD)urlPath.size();

            if (!WinHttpCrackUrl(fetchUrl.c_str(), (DWORD)fetchUrl.length(), 0, &urlComp)) {
                break;
            }

            finalHost.assign(hostName.begin(), hostName.begin() + urlComp.dwHostNameLength);
            finalPath.assign(urlPath.begin(), urlPath.begin() + urlComp.dwUrlPathLength);
            finalPort = urlComp.nPort;
            finalFlags = (urlComp.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;

            HINTERNET hConnect = WinHttpConnect(hSession, finalHost.c_str(), finalPort, 0);
            if (!hConnect) break;

            HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", finalPath.c_str(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, finalFlags);
            if (!hRequest) {
                WinHttpCloseHandle(hConnect);
                break;
            }

            ConfigureWinHttpRequest(hRequest, secFlags, redirectPolicy);

            std::wstring browserHdrs = BuildRequestHeaders(actualUA, fetchUrl);
            if (!IsGoogleVideoUrl(fetchUrl) && sendRangeHeader) {
                browserHdrs += L"Range: bytes=0-0\r\n";
            }

            WinHttpAddRequestHeaders(hRequest, browserHdrs.c_str(), (DWORD)browserHdrs.length(), WINHTTP_ADDREQ_FLAG_ADD);

            if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(hRequest, NULL)) {
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                if (probeRetries < 2 && !m_isPaused && !m_isCanceled) {
                    probeRetries++;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                    continue;
                }
                break;
            }

            DWORD statusCode = 0;
            DWORD scSize = sizeof(statusCode);
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &scSize, WINHTTP_NO_HEADER_INDEX);

            // Retry probe without Range before UA fallback when server/GCS rejects Range: bytes=0-0
            if (sendRangeHeader && (statusCode == 416 || statusCode == 400 || statusCode == 501 ||
                (statusCode == 403 && IsGoogleDomainUrl(fetchUrl)))) {
                sendRangeHeader = false;
                redirectHops--;
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                continue;
            }

            // Bypass Cloudflare/WAF block when browser UA is blocked on non-browser TLS (never on Google domains)
            if ((statusCode == 403 || statusCode == 406) && !triedUAFallback && ShouldUseCurlFallback(fetchUrl)) {
                triedUAFallback = true;
                actualUA = L"curl/8.4.0";
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                WinHttpCloseHandle(hSession);
                hSession = WinHttpOpen(actualUA.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
                if (!hSession) break;
                ConfigureWinHttpSession(hSession, redirectPolicy);
                continue;
            }

            // If a saved redirect CDN URL expired across a PC reboot/restart, automatically re-resolve originalUrl
            if ((statusCode == 401 || statusCode == 403 || statusCode == 404 || statusCode == 410) &&
                !m_item->originalUrl.empty() && fetchUrl != m_item->originalUrl && !triedOriginalUrl) {
                triedOriginalUrl = true;
                fetchUrl = m_item->originalUrl;
                triedUAFallback = false;
                sendRangeHeader = true;
                redirectHops = 0;
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                continue;
            }

            if ((statusCode == 429 || statusCode >= 500) && probeRetries < 2 && !m_isPaused && !m_isCanceled) {
                probeRetries++;
                redirectHops--;
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                std::this_thread::sleep_for(std::chrono::milliseconds(1000 * probeRetries));
                continue;
            }

            if (statusCode == 301 || statusCode == 302 || statusCode == 303 || statusCode == 307 || statusCode == 308) {
                std::vector<wchar_t> locHeader(8192, 0);
                DWORD locSize = (DWORD)(locHeader.size() * sizeof(wchar_t));
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, locHeader.data(), &locSize, WINHTTP_NO_HEADER_INDEX)) {
                    std::vector<wchar_t> combBuf(8192, 0);
                    DWORD combLen = (DWORD)combBuf.size();
                    if (SUCCEEDED(UrlCombineW(fetchUrl.c_str(), locHeader.data(), combBuf.data(), &combLen, 0))) {
                        fetchUrl = combBuf.data();
                    } else {
                        fetchUrl = locHeader.data();
                    }
                    WinHttpCloseHandle(hRequest);
                    WinHttpCloseHandle(hConnect);
                    continue;
                }
            }

            // Extract real filename from Content-Disposition
            wchar_t cdHeader[1024] = { 0 };
            DWORD cdSize = sizeof(cdHeader);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_DISPOSITION, WINHTTP_HEADER_NAME_BY_INDEX, cdHeader, &cdSize, WINHTTP_NO_HEADER_INDEX)) {
                std::wstring parsed = ExtractFilenameFromContentDisposition(cdHeader);
                if (!parsed.empty()) {
                    std::wstring sanitized = SanitizeFilename(parsed);
                    if (m_item->fileName.empty() || m_item->fileName == L"download.bin" || m_item->fileName == L"uc" || m_item->fileName.find(L'.') == std::wstring::npos) {
                        m_item->fileName = sanitized;
                        UpdateItemCategoryFromExt(m_item.get());
                    }
                }
            }

            // Check for Google Drive virus warning in HTML or expired session
            wchar_t ctHeader[256] = { 0 };
            DWORD ctSize = sizeof(ctHeader);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, ctHeader, &ctSize, WINHTTP_NO_HEADER_INDEX)) {
                std::wstring ct = ctHeader;
                std::transform(ct.begin(), ct.end(), ct.begin(), ::towlower);
                bool isHtml = (ct.find(L"text/html") != std::wstring::npos);
                bool isJson = (ct.find(L"application/json") != std::wstring::npos);
                if (isHtml) {
                    if (IsGoogleDriveUrl(fetchUrl)) {
                        std::wstring nextConfirmUrl;
                        if (TryResolveGoogleDriveConfirmUrl(hRequest, fetchUrl, nextConfirmUrl)) {
                            fetchUrl = nextConfirmUrl;
                            WinHttpCloseHandle(hRequest);
                            WinHttpCloseHandle(hConnect);
                            continue;
                        }
                        if (!IsExpectedWebResponseFilename(m_item->fileName, false)) {
                            m_item->description = L"Google Drive quota exceeded, login required, or access denied";
                            WinHttpCloseHandle(hRequest);
                            WinHttpCloseHandle(hConnect);
                            break;
                        }
                    } else {
                        std::wstring metaUrl;
                        if (TryResolveHtmlMetaRefreshUrl(hRequest, fetchUrl, metaUrl)) {
                            fetchUrl = metaUrl;
                            WinHttpCloseHandle(hRequest);
                            WinHttpCloseHandle(hConnect);
                            continue;
                        }
                        if (!IsExpectedWebResponseFilename(m_item->fileName, false)) {
                            bool expiredHint = m_item->totalBytes > 5 * 1024 * 1024 ||
                                               fetchUrl.find(L"accounts.google.com") != std::wstring::npos ||
                                               fetchUrl.find(L"/signin/") != std::wstring::npos;
                            m_item->description = expiredHint
                                ? L"Address expired. Right-click -> Refresh Download Address"
                                : L"Server returned web page instead of file (try starting from browser)";
                            WinHttpCloseHandle(hRequest);
                            WinHttpCloseHandle(hConnect);
                            break;
                        }
                    }
                } else if (isJson && !IsExpectedWebResponseFilename(m_item->fileName, true)) {
                    m_item->description = L"Server returned JSON error instead of file (try starting from browser)";
                    WinHttpCloseHandle(hRequest);
                    WinHttpCloseHandle(hConnect);
                    break;
                }
            }

            if (statusCode == 206) {
                wchar_t contentRange[128] = { 0 };
                DWORD crSize = sizeof(contentRange);
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX, contentRange, &crSize, WINHTTP_NO_HEADER_INDEX)) {
                    wchar_t* slash = wcschr(contentRange, L'/');
                    if (slash && slash[1] != L'*') {
                        totalLength = _wcstoui64(slash + 1, NULL, 10);
                    }
                }
                supportsRanges = (totalLength > 0);
                probeFinished = true;
            } else if (statusCode == 200) {
                wchar_t lenHeader[64] = { 0 };
                DWORD lenSize = sizeof(lenHeader);
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenHeader, &lenSize, WINHTTP_NO_HEADER_INDEX)) {
                    totalLength = _wcstoui64(lenHeader, NULL, 10);
                }
                wchar_t rangeHeader[64] = { 0 };
                DWORD rangeSize = sizeof(rangeHeader);
                if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_ACCEPT_RANGES, WINHTTP_HEADER_NAME_BY_INDEX, rangeHeader, &rangeSize, WINHTTP_NO_HEADER_INDEX)) {
                    if (_wcsicmp(rangeHeader, L"bytes") == 0) {
                        supportsRanges = true;
                    }
                }
                probeFinished = true;
            }

            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            break;
        }

        WinHttpCloseHandle(hSession);

        if (m_item->description.find(L"expired") != std::wstring::npos ||
            m_item->description.find(L"Google Drive") != std::wstring::npos ||
            m_item->description.find(L"web page instead") != std::wstring::npos ||
            m_item->description.find(L"JSON error") != std::wstring::npos) {
            m_item->status = DownloadStatus::Error;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnFinished(m_item->id, false, m_item->description);
            }
            m_isRunning = false;
            return;
        }

        // Preserve partial segments if resuming and the server probe failed (e.g. offline immediately after boot)
        if (!probeFinished && m_item->downloadedBytes > 0) {
            m_item->status = DownloadStatus::Error;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            m_item->description = L"Unable to reconnect for resume. Click Resume or Refresh Download Address.";
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnFinished(m_item->id, false, m_item->description);
            }
            m_isRunning = false;
            return;
        }

        // YouTube clen parameter fallback
        if (totalLength == 0) {
            size_t clenPos = fetchUrl.find(L"clen=");
            if (clenPos != std::wstring::npos) {
                size_t valStart = clenPos + 5;
                size_t ampPos = fetchUrl.find(L'&', valStart);
                std::wstring clenStr = (ampPos != std::wstring::npos) ?
                    fetchUrl.substr(valStart, ampPos - valStart) : fetchUrl.substr(valStart);
                totalLength = _wcstoui64(clenStr.c_str(), NULL, 10);
                if (totalLength > 0) supportsRanges = true;
            }
        }

        if (m_item->originalUrl.empty()) {
            m_item->originalUrl = m_item->url;
        }
        m_item->url = fetchUrl;
        if (totalLength > 0) {
            m_item->totalBytes = totalLength;
        }
        m_item->resumeCapable = supportsRanges;

        // Ensure target directory exists
        wchar_t fullFilePath[MAX_PATH];
        PathCombineW(fullFilePath, m_item->savePath.c_str(), m_item->fileName.c_str());
        SHCreateDirectoryExW(NULL, m_item->savePath.c_str(), NULL);

        // Determine connections count to saturate bandwidth cleanly while respecting cloud CDN limits
        int numConns = 1;
        int userConns = m_item->numConnections > 0 ? m_item->numConnections : 24;
        if (!IsGoogleVideoUrl(fetchUrl) && supportsRanges && totalLength > 512 * 1024) {
            numConns = GetRecommendedMaxConnections(fetchUrl, userConns);
            int maxBySize = (int)(totalLength / (256 * 1024));
            if (maxBySize < 1) maxBySize = 1;
            if (numConns > maxBySize) numConns = maxBySize;
        }

        // If single stream is selected, use DownloadSingleStreamDirect directly for 100% rock-solid reliability
        if (numConns <= 1) {
            {
                std::lock_guard<std::mutex> lock(m_item->connMutex);
                m_item->connections.clear();
                ConnectionInfo conn;
                conn.id = 1;
                conn.startByte = 0;
                conn.endByte = (totalLength > 0) ? (totalLength - 1) : 0;
                conn.downloadedBytes = 0;
                conn.status = L"Connecting...";
                m_item->connections.push_back(conn);
            }

            m_item->status = DownloadStatus::Downloading;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);

            uint64_t finalDownloaded = 0;
            bool ok = DownloadSingleStreamDirect(fetchUrl, fullFilePath, finalDownloaded, 0, L"Sequential");

            if (m_isPaused) {
                m_item->status = DownloadStatus::Paused;
                if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Paused);
            } else if (m_isCanceled) {
                m_item->status = DownloadStatus::Canceled;
                if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Canceled);
            } else if (ok && (totalLength > 0 ? (finalDownloaded >= totalLength) : (finalDownloaded > 0))) {
                if (finalDownloaded > 0) m_item->downloadedBytes = finalDownloaded;
                if (m_item->totalBytes == 0) m_item->totalBytes = m_item->downloadedBytes;
                m_item->status = DownloadStatus::Complete;
                m_item->speedBytesPerSec = 0;
                m_item->timeLeftSec = 0;
                if (m_callback) {
                    m_callback->OnProgress(m_item->id);
                    m_callback->OnFinished(m_item->id, true, L"");
                }
            } else {
                m_item->status = DownloadStatus::Error;
                m_item->speedBytesPerSec = 0;
                m_item->timeLeftSec = 0;
                if (m_callback) {
                    m_callback->OnProgress(m_item->id);
                    m_callback->OnFinished(m_item->id, false, L"Connection error or server rejected transfer");
                }
            }

            m_isRunning = false;
            return;
        }

        // Multi-connection accelerated download with dynamic tail work-stealing & reboot resume
        auto initConnsSnap = m_item->GetConnectionsSnapshot();
        uint64_t connsSavedTotal = 0;
        for (const auto& c : initConnsSnap) connsSavedTotal += c.downloadedBytes;
        if (m_item->downloadedBytes == 0 && connsSavedTotal > 0) {
            m_item->downloadedBytes = connsSavedTotal;
        }

        WIN32_FILE_ATTRIBUTE_DATA partialFad = {};
        bool partialExists = (GetFileAttributesExW(fullFilePath, GetFileExInfoStandard, &partialFad) != FALSE);
        uint64_t diskSize = partialExists ? (((uint64_t)partialFad.nFileSizeHigh << 32) | partialFad.nFileSizeLow) : 0;

        bool isResuming = (m_item->resumeCapable && !initConnsSnap.empty() && m_item->downloadedBytes > 0 && partialExists && diskSize > 0);
        if (isResuming && totalLength > 0) {
            std::vector<std::pair<uint64_t, uint64_t>> ranges;
            ranges.reserve(initConnsSnap.size());
            for (const auto& c : initConnsSnap) {
                if (c.endByte >= c.startByte) ranges.emplace_back(c.startByte, c.endByte);
            }
            std::sort(ranges.begin(), ranges.end());
            bool validPartition = (!ranges.empty() && ranges.front().first == 0 && ranges.back().second == totalLength - 1);
            for (size_t i = 1; i < ranges.size() && validPartition; i++) {
                if (ranges[i].first != ranges[i - 1].second + 1) {
                    validPartition = false;
                }
            }
            if (!validPartition) {
                isResuming = false;
                m_item->downloadedBytes = 0;
            }
        }
        if (!isResuming) {
            {
                std::lock_guard<std::mutex> lock(m_item->connMutex);
                m_item->connections.clear();
                uint64_t chunkSize = (numConns > 1 && totalLength > 0) ? (totalLength / numConns) : totalLength;

                for (int i = 0; i < numConns; i++) {
                    ConnectionInfo conn;
                    conn.id = i + 1;
                    conn.startByte = (uint64_t)i * chunkSize;
                    conn.endByte = (i == numConns - 1 && totalLength > 0) ? (totalLength - 1) : (((uint64_t)(i + 1) * chunkSize) - 1);
                    conn.downloadedBytes = 0;
                    conn.status = L"Connecting...";
                    m_item->connections.push_back(conn);
                }
            }

            HANDLE hFile = CreateFileW(fullFilePath, GENERIC_WRITE | GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

            if (hFile != INVALID_HANDLE_VALUE) {
                DWORD dwReturned = 0;
                DeviceIoControl(hFile, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &dwReturned, NULL);

                if (totalLength > 200 * 1024) {
                    LARGE_INTEGER li;
                    li.QuadPart = totalLength;
                    SetFilePointerEx(hFile, li, NULL, FILE_BEGIN);
                    SetEndOfFile(hFile);
                }
                CloseHandle(hFile);
            }
        } else {
            if (totalLength > 200 * 1024 && diskSize < totalLength) {
                HANDLE hFile = CreateFileW(fullFilePath, GENERIC_WRITE | GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                if (hFile != INVALID_HANDLE_VALUE) {
                    DWORD dwReturned = 0;
                    DeviceIoControl(hFile, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &dwReturned, NULL);
                    LARGE_INTEGER li;
                    li.QuadPart = totalLength;
                    SetFilePointerEx(hFile, li, NULL, FILE_BEGIN);
                    SetEndOfFile(hFile);
                    CloseHandle(hFile);
                }
            }
            auto now = std::chrono::steady_clock::now();
            std::lock_guard<std::mutex> lock(m_item->connMutex);
            for (auto& conn : m_item->connections) {
                conn.lastProgressTime = now;
                uint64_t segLen = (conn.endByte >= conn.startByte) ? (conn.endByte - conn.startByte + 1) : 0;
                if (segLen > 0 && conn.downloadedBytes >= segLen) {
                    conn.status = L"Complete";
                } else {
                    conn.status = L"Connecting...";
                }
            }
        }

        m_item->status = DownloadStatus::Downloading;
        if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Downloading);

        // Robust Outer Auto-Recovery Loop (Auto-reconnects on network interruptions)
        int outerRetries = 0;
        const int maxOuterRetries = 15;

        while (m_isRunning && !m_isPaused && !m_isCanceled) {
            auto cycleConns = m_item->GetConnectionsSnapshot();
            m_workerThreads.clear();
            m_workerThreads.resize(cycleConns.size());

            // Spawn connection worker threads ONLY for incomplete chunks, slightly staggered to prevent TCP SYN/TLS burst drops
            bool spawnedAny = false;
            for (int i = 0; i < (int)cycleConns.size(); i++) {
                uint64_t segLen = (cycleConns[i].endByte >= cycleConns[i].startByte) ?
                    (cycleConns[i].endByte - cycleConns[i].startByte + 1) : 0;
                if (segLen > 0 && cycleConns[i].downloadedBytes >= segLen) {
                    std::lock_guard<std::mutex> lock(m_item->connMutex);
                    if (i < (int)m_item->connections.size()) m_item->connections[i].status = L"Complete";
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(m_item->connMutex);
                    if (i < (int)m_item->connections.size()) {
                        m_item->connections[i].status = L"Connecting...";
                        m_item->connections[i].lastProgressTime = std::chrono::steady_clock::now();
                    }
                }
                if (spawnedAny && !m_isPaused && !m_isCanceled) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                m_workerThreads[i] = std::thread(&DownloadTask::WorkerThread, this, i, finalHost, finalPort, finalPath, finalFlags, fullFilePath);
                spawnedAny = true;
            }

            // Smooth sliding-window speed & progress monitor loop
            SpeedTracker speedTracker(m_item->downloadedBytes);

            while (m_isRunning && !m_isPaused && !m_isCanceled) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));

                auto snapConns = m_item->GetConnectionsSnapshot();
                uint64_t currentDownloaded = 0;
                bool allComplete = true;
                bool anyWorkerRunning = false;

                for (size_t i = 0; i < snapConns.size(); i++) {
                    currentDownloaded += snapConns[i].downloadedBytes;
                    uint64_t segLen = (snapConns[i].endByte >= snapConns[i].startByte) ?
                        (snapConns[i].endByte - snapConns[i].startByte + 1) : 0;

                    bool isChunkDone = (segLen > 0 && snapConns[i].downloadedBytes >= segLen) || (snapConns[i].status == L"Complete");
                    if (!isChunkDone) {
                        allComplete = false;
                        const std::wstring& st = snapConns[i].status;
                        if (st == L"Connecting..." || st == L"Send GET..." || st == L"Receiving data..." ||
                            st.find(L"Retrying") != std::wstring::npos || st.find(L"Reconnecting") != std::wstring::npos) {
                            anyWorkerRunning = true;
                        }
                    }
                }

                m_item->downloadedBytes = currentDownloaded;
                m_item->speedBytesPerSec = speedTracker.Update(currentDownloaded);
                if (m_item->speedBytesPerSec > 1.0 && m_item->totalBytes > currentDownloaded) {
                    m_item->timeLeftSec = (double)(m_item->totalBytes - currentDownloaded) / m_item->speedBytesPerSec;
                } else {
                    m_item->timeLeftSec = 0.0;
                }

                if (m_callback) m_callback->OnProgress(m_item->id);

                if (allComplete && (totalLength == 0 || currentDownloaded >= totalLength)) {
                    if (m_item->totalBytes == 0 && currentDownloaded > 0) {
                        m_item->totalBytes = currentDownloaded;
                    }
                    break;
                }

                if (!anyWorkerRunning) {
                    break;
                }
            }

            for (auto& t : m_workerThreads) {
                if (t.joinable()) t.join();
            }

            auto postConns = m_item->GetConnectionsSnapshot();
            bool allSegmentsComplete = true;
            bool addressExpired = false;
            uint64_t postDownloaded = 0;
            bool rangeRejected = false;
            for (const auto& conn : postConns) {
                postDownloaded += conn.downloadedBytes;
                uint64_t segLen = (conn.endByte >= conn.startByte) ? (conn.endByte - conn.startByte + 1) : 0;
                if (segLen > 0 && conn.downloadedBytes < segLen) {
                    allSegmentsComplete = false;
                }
                if (conn.status == L"Address expired" || conn.status == L"HTTP 401" || conn.status == L"HTTP 403") {
                    addressExpired = true;
                }
                if (conn.status == L"Range rejected" || conn.status == L"HTTP 400" || conn.status == L"HTTP 416") {
                    rangeRejected = true;
                }
            }
            m_item->downloadedBytes = postDownloaded;

            if (allSegmentsComplete && (totalLength == 0 || m_item->downloadedBytes >= totalLength)) {
                break;
            }

            if (m_isPaused || m_isCanceled) {
                break;
            }

            if (addressExpired || rangeRejected) {
                break;
            }

            if (outerRetries < maxOuterRetries && !m_isPaused && !m_isCanceled) {
                outerRetries++;
                for (int sec = 3; sec > 0 && !m_isPaused && !m_isCanceled; sec--) {
                    {
                        std::lock_guard<std::mutex> lock(m_item->connMutex);
                        for (auto& c : m_item->connections) {
                            uint64_t segLen = (c.endByte >= c.startByte) ? (c.endByte - c.startByte + 1) : 0;
                            if (segLen > 0 && c.downloadedBytes < segLen) {
                                c.status = L"Reconnecting in " + std::to_wstring(sec) + L"s (Attempt " + std::to_wstring(outerRetries) + L"/" + std::to_wstring(maxOuterRetries) + L")...";
                            }
                        }
                    }
                    if (m_callback) m_callback->OnProgress(m_item->id);
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
                if (m_isPaused || m_isCanceled) break;
                continue;
            }

            break;
        }

        // Final tally
        auto finalConns = m_item->GetConnectionsSnapshot();
        uint64_t finalDownloaded = 0;
        bool allSegmentsComplete = true;
        bool hadExpiredAuth = false;
        bool shouldTrySequentialFallback = false;
        for (const auto& conn : finalConns) {
            finalDownloaded += conn.downloadedBytes;
            uint64_t segLen = (conn.endByte >= conn.startByte) ? (conn.endByte - conn.startByte + 1) : 0;
            if (segLen > 0 && conn.downloadedBytes < segLen) {
                allSegmentsComplete = false;
            }
            if (conn.status == L"Address expired" || conn.status == L"HTTP 401" || conn.status == L"HTTP 403") {
                hadExpiredAuth = true;
                shouldTrySequentialFallback = true;
            }
            if (conn.status == L"Range rejected" || conn.status == L"HTTP 400" ||
                conn.status == L"HTTP 416" || conn.status == L"HTTP 429" || conn.status == L"HTTP 503") {
                shouldTrySequentialFallback = true;
            }
        }
        m_item->downloadedBytes = finalDownloaded;

        if (!m_isPaused && !m_isCanceled &&
            !(allSegmentsComplete && (totalLength == 0 || finalDownloaded >= totalLength)) &&
            (shouldTrySequentialFallback || IsGoogleDomainUrl(fetchUrl) || IsCloudOrProtectedUrl(fetchUrl) || finalDownloaded == 0)) {
            {
                std::lock_guard<std::mutex> lock(m_item->connMutex);
                m_item->connections.clear();
                ConnectionInfo conn;
                conn.id = 1;
                conn.startByte = 0;
                conn.endByte = (totalLength > 0) ? (totalLength - 1) : 0;
                conn.downloadedBytes = 0;
                conn.status = L"Falling back to single stream...";
                m_item->connections.push_back(conn);
            }
            m_item->downloadedBytes = 0;
            m_item->description.clear();
            m_item->resumeCapable = false;
            if (m_callback) m_callback->OnProgress(m_item->id);

            uint64_t seqDownloaded = 0;
            bool seqOk = DownloadSingleStreamDirect(fetchUrl, fullFilePath, seqDownloaded, 0, L"Sequential", 0, true);
            if (!seqOk && !m_isPaused && !m_isCanceled && !m_item->originalUrl.empty() && m_item->originalUrl != fetchUrl) {
                seqDownloaded = 0;
                m_item->downloadedBytes = 0;
                seqOk = DownloadSingleStreamDirect(m_item->originalUrl, fullFilePath, seqDownloaded, 0, L"Sequential", 0, true);
            }
            if (seqOk) {
                if (seqDownloaded > 0) finalDownloaded = seqDownloaded;
                else finalDownloaded = m_item->downloadedBytes;
                m_item->downloadedBytes = finalDownloaded;
                uint64_t expectedTotal = (m_item->totalBytes > 0) ? m_item->totalBytes : totalLength;
                if (expectedTotal == 0 && finalDownloaded > 0) {
                    expectedTotal = finalDownloaded;
                    m_item->totalBytes = finalDownloaded;
                }
                if (expectedTotal == 0 || finalDownloaded >= expectedTotal) {
                    totalLength = expectedTotal;
                    allSegmentsComplete = true;
                }
            }
        }

        if (m_isPaused) {
            m_item->status = DownloadStatus::Paused;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Paused);
        } else if (m_isCanceled) {
            m_item->status = DownloadStatus::Canceled;
            if (m_callback) m_callback->OnStatusChange(m_item->id, DownloadStatus::Canceled);
        } else if (allSegmentsComplete && (totalLength == 0 || finalDownloaded >= totalLength)) {
            m_item->status = DownloadStatus::Complete;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnFinished(m_item->id, true, L"");
            }
        } else {
            m_item->status = DownloadStatus::Error;
            m_item->speedBytesPerSec = 0;
            m_item->timeLeftSec = 0;
            if (hadExpiredAuth && m_item->description.empty()) {
                m_item->description = L"Address expired. Right-click -> Refresh Download Address";
            } else if (m_item->description.empty() || m_item->description.find(L"expired") == std::wstring::npos) {
                m_item->description = L"Network disconnected or server closed (Right-click -> Refresh or Resume)";
            }
            if (m_callback) {
                m_callback->OnProgress(m_item->id);
                m_callback->OnFinished(m_item->id, false, m_item->description);
            }
        }

        m_isRunning = false;
    }

    void WorkerThread(int connIndex, const std::wstring host, INTERNET_PORT port, const std::wstring path, DWORD flags, const std::wstring filePath) {
        if (!m_item) return;
        int initWorkers = (m_item->numConnections > 0) ? m_item->numConnections : 24;
        SegmentPoolConfig pool;
        pool.segments = &m_item->connections;
        pool.segMutex = &m_item->connMutex;
        pool.initialWorkers = initWorkers;
        pool.maxAllowedSegments = initWorkers + (std::min)(8, initWorkers);
        pool.dashTargetSlot = -1;
        pool.enforceSpeedLimit = true;
        RunSegmentedWorker(connIndex, host, port, path, flags, filePath, pool);
    }
};

DownloadEngine::DownloadEngine() {
    wchar_t appData[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, appData))) {
        PathCombineW(appData, appData, L"TafimIDM");
        CreateDirectoryW(appData, NULL);
        wchar_t dataPath[MAX_PATH];
        PathCombineW(dataPath, appData, L"downloads.dat");
        m_dataFile = dataPath;
    }

    // Load max default connections from registry
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Tafim", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        DWORD dwVal = 0, dwSize = sizeof(dwVal);
        if (RegQueryValueExW(hKey, L"MaxConnections", NULL, NULL, (LPBYTE)&dwVal, &dwSize) == ERROR_SUCCESS && dwVal >= 1 && dwVal <= 32) {
            m_defaultNumConnections = (int)dwVal;
        }
        RegCloseKey(hKey);
    }

    LoadDownloads();
}

DownloadEngine::~DownloadEngine() {
    PrepareForShutdown();
}

std::shared_ptr<DownloadTask> DownloadEngine::FindTask(int id) {
    for (auto& task : m_tasks) {
        if (task && task->GetId() == id) return task;
    }
    return nullptr;
}

int DownloadEngine::AddDownload(const std::wstring& url, const std::wstring& saveFolder, const std::wstring& customFilename, const std::wstring& category,
    const std::wstring& userAgent, const std::wstring& cookies, const std::wstring& referer,
    const std::wstring& audioUrl, bool isDash, int qualityHeight,
    bool audioOnly, const std::wstring& audioFormat, const std::wstring& audioBitrate) {
    int newId = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        auto item = std::make_shared<DownloadItem>();
        item->id = m_nextId++;
        item->url = url;
        item->originalUrl = url;
        item->audioUrl = audioUrl;
        item->audioOnly = audioOnly;
        item->audioFormat = NormalizeAudioFormat(audioFormat);
        item->audioBitrate = audioBitrate.empty() ? L"320" : audioBitrate;
        item->isDash = audioOnly ? false : (isDash || !audioUrl.empty());
        item->qualityHeight = audioOnly ? 0 : qualityHeight;
        item->savePath = saveFolder;
        item->category = audioOnly ? L"Music" : category;
        item->userAgent = userAgent;
        item->cookies = cookies;
        item->referer = referer;

        if (!customFilename.empty()) {
            item->fileName = customFilename;
        } else if (audioOnly) {
            std::wstring ext = GetAudioOutputExtension(item->audioFormat);
            item->fileName = L"audio." + ext;
        } else {
            size_t lastSlash = url.find_last_of(L"/\\");
            if (lastSlash != std::wstring::npos && lastSlash + 1 < url.length()) {
                std::wstring f = url.substr(lastSlash + 1);
                size_t qmark = f.find(L'?');
                if (qmark != std::wstring::npos) f = f.substr(0, qmark);
                item->fileName = f.empty() ? L"download.bin" : f;
            } else {
                item->fileName = L"download.bin";
            }
        }

        UpdateItemCategoryFromExt(item.get());

        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t dateBuf[64];
        swprintf_s(dateBuf, L"%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
        item->dateAdded = dateBuf;
        item->lastTryDate = dateBuf;

        item->speedLimitEnabled = m_globalSpeedLimitEnabled;
        item->speedLimitKBps = m_globalSpeedLimitKBps;
        item->numConnections = m_defaultNumConnections;

        m_items.push_back(item);
        newId = item->id;
    }
    SaveDownloads();
    return newId;
}

int DownloadEngine::AddLocalAudioExtraction(const std::wstring& sourceFilePath, const std::wstring& saveFolder,
    const std::wstring& audioFormat, const std::wstring& audioBitrate) {
    wchar_t* srcFn = PathFindFileNameW(sourceFilePath.c_str());
    std::wstring normFmt = NormalizeAudioFormat(audioFormat);
    std::wstring base = StripKnownMediaExtension(SanitizeFilename(srcFn ? srcFn : L"audio"));
    if (base.empty()) base = L"audio";
    std::wstring outFileName = base + L"." + GetAudioOutputExtension(normFmt);
    return AddDownload(L"localfile://" + sourceFilePath, saveFolder, outFileName, L"Music",
        L"", L"", L"", L"", false, 0, true, normFmt, audioBitrate);
}

void DownloadEngine::SetGlobalSpeedLimit(bool enabled, uint32_t kbps) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_globalSpeedLimitEnabled = enabled;
    m_globalSpeedLimitKBps = kbps;
    for (auto& item : m_items) {
        if (item) {
            item->speedLimitEnabled = enabled;
            item->speedLimitKBps = kbps;
        }
    }
}

bool DownloadEngine::StartDownload(int downloadId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto item = GetItem(downloadId);
    if (!item) return false;

    auto task = FindTask(downloadId);
    if (!task) {
        task = std::make_shared<DownloadTask>(item, m_callback);
        m_tasks.push_back(task);
    }
    task->Start();
    return true;
}

bool DownloadEngine::PauseDownload(int downloadId) {
    std::shared_ptr<DownloadTask> task;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        task = FindTask(downloadId);
    }
    if (task) {
        task->Pause();
        SaveDownloads();
        return true;
    }
    return false;
}

bool DownloadEngine::ResumeDownload(int downloadId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto item = GetItem(downloadId);
    if (!item || item->status == DownloadStatus::Complete) return false;
    item->description = L"";
    auto task = FindTask(downloadId);
    if (task) {
        task->Start();
        return true;
    }
    task = std::make_shared<DownloadTask>(item, m_callback);
    m_tasks.push_back(task);
    task->Start();
    return true;
}

bool DownloadEngine::CancelDownload(int downloadId) {
    std::shared_ptr<DownloadTask> task;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        task = FindTask(downloadId);
    }
    if (task) {
        task->Cancel();
        SaveDownloads();
        return true;
    }
    return false;
}

bool DownloadEngine::DeleteDownload(int downloadId, bool deleteFile) {
    std::shared_ptr<DownloadTask> task;
    std::wstring delFilePath;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        task = FindTask(downloadId);
        if (task) {
            task->Stop();
        }
        m_tasks.erase(std::remove_if(m_tasks.begin(), m_tasks.end(), [downloadId](const std::shared_ptr<DownloadTask>& t) {
            return t && t->GetId() == downloadId;
        }), m_tasks.end());

        for (auto it = m_items.begin(); it != m_items.end(); ++it) {
            if ((*it)->id == downloadId) {
                if (deleteFile) {
                    wchar_t fullPath[MAX_PATH];
                    PathCombineW(fullPath, (*it)->savePath.c_str(), (*it)->fileName.c_str());
                    delFilePath = fullPath;
                }
                m_items.erase(it);
                found = true;
                break;
            }
        }
    }
    if (found) {
        if (!delFilePath.empty()) DeleteFileW(delFilePath.c_str());
        SaveDownloads();
        return true;
    }
    return false;
}

bool DownloadEngine::UpdateDownloadUrl(int downloadId, const std::wstring& newUrl) {
    if (newUrl.empty()) return false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto item = GetItem(downloadId);
        if (!item) return false;

        auto task = FindTask(downloadId);
        if (task) {
            task->Stop();
        }
        m_tasks.erase(std::remove_if(m_tasks.begin(), m_tasks.end(), [downloadId](const std::shared_ptr<DownloadTask>& t) {
            return t && t->GetId() == downloadId;
        }), m_tasks.end());

        item->url = newUrl;
        item->originalUrl = newUrl;
        if (item->status == DownloadStatus::Error) {
            item->status = DownloadStatus::Paused;
        }
        item->description = L"";
        std::lock_guard<std::mutex> clock(item->connMutex);
        for (auto& conn : item->connections) {
            uint64_t segLen = (conn.endByte >= conn.startByte) ? (conn.endByte - conn.startByte + 1) : 0;
            if (segLen > 0 && conn.downloadedBytes >= segLen) {
                conn.status = L"Complete";
            } else {
                conn.status = L"Paused";
            }
        }
    }
    SaveDownloads();
    return true;
}

std::shared_ptr<DownloadItem> DownloadEngine::GetItem(int downloadId) {
    for (auto& item : m_items) {
        if (item->id == downloadId) return item;
    }
    return nullptr;
}

std::vector<std::shared_ptr<DownloadItem>> DownloadEngine::GetAllItems() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_items;
}

static std::wstring EscapeField(const std::wstring& str) {
    std::wstring out;
    out.reserve(str.size());
    for (wchar_t ch : str) {
        if (ch == L'\t') out += L"\\t";
        else if (ch == L'\r') out += L"\\r";
        else if (ch == L'\n') out += L"\\n";
        else if (ch == L'\\') out += L"\\\\";
        else out += ch;
    }
    return out;
}

static std::wstring UnescapeField(const std::wstring& str) {
    std::wstring out;
    out.reserve(str.size());
    for (size_t i = 0; i < str.size(); ++i) {
        if (str[i] == L'\\' && i + 1 < str.size()) {
            wchar_t next = str[i + 1];
            if (next == L't') { out += L'\t'; ++i; }
            else if (next == L'r') { out += L'\r'; ++i; }
            else if (next == L'n') { out += L'\n'; ++i; }
            else if (next == L'\\') { out += L'\\'; ++i; }
            else { out += str[i]; }
        } else {
            out += str[i];
        }
    }
    return out;
}

void DownloadEngine::CheckpointActiveDownloads() {
    uint64_t nowMs = GetTickCount64();
    uint64_t prev = m_lastCheckpointTick.load();
    if (nowMs - prev < 3000) return;

    bool hasActive = false;
    auto itemsSnap = GetAllItems();
    for (const auto& item : itemsSnap) {
        if (item && (item->status == DownloadStatus::Downloading || item->status == DownloadStatus::Connecting)) {
            hasActive = true;
            break;
        }
    }
    if (!hasActive) return;

    m_lastCheckpointTick.store(nowMs);
    SaveDownloads();
}

void DownloadEngine::PrepareForShutdown() {
    std::vector<std::shared_ptr<DownloadTask>> tasksSnap;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        tasksSnap = m_tasks;
    }
    for (auto& task : tasksSnap) {
        if (task) task->PauseForShutdown();
    }
    SaveDownloads();
}

void DownloadEngine::SaveDownloads() {
    if (m_dataFile.empty()) return;
    std::lock_guard<std::mutex> saveLock(m_saveMutex);

    auto itemsSnap = GetAllItems();
    std::wstring tmpPath = m_dataFile + L".tmp";
    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return;

    WORD bom = 0xFEFF;
    DWORD written = 0;
    WriteFile(hFile, &bom, sizeof(bom), &written, NULL);

    std::wstring content;
    for (const auto& item : itemsSnap) {
        if (!item) continue;
        int statusVal = (int)item->status;
        if (item->status == DownloadStatus::Downloading || item->status == DownloadStatus::Connecting || item->status == DownloadStatus::Queued) {
            statusVal = (int)DownloadStatus::Paused;
        }

        std::wstring connStr;
        auto conns = item->GetConnectionsSnapshot();
        for (size_t c = 0; c < conns.size(); c++) {
            if (c > 0) connStr += L";";
            const auto& ci = conns[c];
            connStr += std::to_wstring(ci.id) + L"," +
                       std::to_wstring(ci.startByte) + L"," +
                       std::to_wstring(ci.endByte) + L"," +
                       std::to_wstring(ci.downloadedBytes);
        }

        std::wstringstream ss;
        ss << item->id << L"\t"
           << EscapeField(item->url) << L"\t"
           << EscapeField(item->fileName) << L"\t"
           << EscapeField(item->savePath) << L"\t"
           << EscapeField(item->category) << L"\t"
           << EscapeField(item->description) << L"\t"
           << EscapeField(item->userAgent) << L"\t"
           << EscapeField(item->cookies) << L"\t"
           << EscapeField(item->referer) << L"\t"
           << item->totalBytes << L"\t"
           << item->downloadedBytes << L"\t"
           << statusVal << L"\t"
           << EscapeField(item->dateAdded) << L"\t"
           << EscapeField(item->lastTryDate) << L"\t"
           << EscapeField(connStr) << L"\t"
           << EscapeField(item->audioUrl) << L"\t"
           << (item->isDash ? 1 : 0) << L"\t"
           << item->qualityHeight << L"\t"
           << (item->audioOnly ? 1 : 0) << L"\t"
           << EscapeField(item->audioFormat) << L"\t"
           << EscapeField(item->audioBitrate) << L"\t"
           << EscapeField(item->originalUrl.empty() ? item->url : item->originalUrl) << L"\r\n";
        content += ss.str();
    }

    if (!content.empty()) {
        WriteFile(hFile, content.c_str(), (DWORD)(content.size() * sizeof(wchar_t)), &written, NULL);
    }

    FlushFileBuffers(hFile);
    CloseHandle(hFile);
    MoveFileExW(tmpPath.c_str(), m_dataFile.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

void DownloadEngine::LoadDownloads() {
    m_items.clear();
    m_nextId = 1;

    if (m_dataFile.empty() || GetFileAttributesW(m_dataFile.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // Fresh install: starts completely blank!
        return;
    }

    HANDLE hFile = CreateFileW(m_dataFile.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return;

    DWORD fileSize = GetFileSize(hFile, NULL);
    if (fileSize < sizeof(WORD)) {
        CloseHandle(hFile);
        return;
    }

    std::vector<BYTE> buf(fileSize + sizeof(wchar_t), 0);
    DWORD readBytes = 0;
    ReadFile(hFile, buf.data(), fileSize, &readBytes, NULL);
    CloseHandle(hFile);

    const wchar_t* pText = (const wchar_t*)buf.data();
    size_t charCount = readBytes / sizeof(wchar_t);
    if (charCount > 0 && pText[0] == 0xFEFF) {
        pText++;
        charCount--;
    }

    std::wstring fullText(pText, charCount);
    std::wstringstream ss(fullText);
    std::wstring line;

    int maxId = 0;
    while (std::getline(ss, line)) {
        while (!line.empty() && (line.back() == L'\r' || line.back() == L'\n')) line.pop_back();
        if (line.empty()) continue;

        std::vector<std::wstring> tokens;
        size_t start = 0;
        while (start < line.size()) {
            size_t tab = line.find(L'\t', start);
            if (tab == std::wstring::npos) {
                tokens.push_back(line.substr(start));
                break;
            } else {
                tokens.push_back(line.substr(start, tab - start));
                start = tab + 1;
            }
        }

        if (tokens.size() >= 14) {
            auto item = std::make_shared<DownloadItem>();
            item->id = _wtoi(tokens[0].c_str());
            item->url = UnescapeField(tokens[1]);
            item->fileName = UnescapeField(tokens[2]);
            item->savePath = UnescapeField(tokens[3]);
            item->category = UnescapeField(tokens[4]);
            item->description = UnescapeField(tokens[5]);
            item->userAgent = UnescapeField(tokens[6]);
            item->cookies = UnescapeField(tokens[7]);
            item->referer = UnescapeField(tokens[8]);
            item->totalBytes = _wcstoui64(tokens[9].c_str(), NULL, 10);
            item->downloadedBytes = _wcstoui64(tokens[10].c_str(), NULL, 10);
            int statusInt = _wtoi(tokens[11].c_str());
            item->status = (DownloadStatus)statusInt;
            item->dateAdded = UnescapeField(tokens[12]);
            item->lastTryDate = UnescapeField(tokens[13]);

            if (tokens.size() >= 15) {
                std::wstring connStr = UnescapeField(tokens[14]);
                if (!connStr.empty()) {
                    std::wstringstream css(connStr);
                    std::wstring chunk;
                    while (std::getline(css, chunk, L';')) {
                        if (chunk.empty()) continue;
                        std::wstringstream chunkSS(chunk);
                        std::wstring part;
                        std::vector<std::wstring> parts;
                        while (std::getline(chunkSS, part, L',')) {
                            parts.push_back(part);
                        }
                        if (parts.size() >= 4) {
                            ConnectionInfo ci;
                            ci.id = _wtoi(parts[0].c_str());
                            ci.startByte = _wcstoui64(parts[1].c_str(), NULL, 10);
                            ci.endByte = _wcstoui64(parts[2].c_str(), NULL, 10);
                            ci.downloadedBytes = _wcstoui64(parts[3].c_str(), NULL, 10);
                            uint64_t segLen = (ci.endByte >= ci.startByte) ? (ci.endByte - ci.startByte + 1) : 0;
                            if (segLen > 0 && ci.downloadedBytes >= segLen) {
                                ci.status = L"Complete";
                            } else {
                                ci.status = L"Paused";
                            }
                            item->connections.push_back(ci);
                        }
                    }
                }
            }

            if (tokens.size() >= 16) item->audioUrl = UnescapeField(tokens[15]);
            if (tokens.size() >= 17) item->isDash = (_wtoi(tokens[16].c_str()) != 0);
            if (tokens.size() >= 18) item->qualityHeight = _wtoi(tokens[17].c_str());
            if (tokens.size() >= 19) item->audioOnly = (_wtoi(tokens[18].c_str()) != 0);
            if (tokens.size() >= 20 && !tokens[19].empty()) item->audioFormat = NormalizeAudioFormat(UnescapeField(tokens[19]));
            if (tokens.size() >= 21 && !tokens[20].empty()) item->audioBitrate = UnescapeField(tokens[20]);
            if (tokens.size() >= 22 && !tokens[21].empty()) item->originalUrl = UnescapeField(tokens[21]);
            else item->originalUrl = item->url;

            if (item->id > maxId) maxId = item->id;
            m_items.push_back(item);
        }
    }

    m_nextId = maxId + 1;
}
