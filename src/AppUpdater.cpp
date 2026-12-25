// MultiCapView (MCV) - GitHub Releases を使ったアップデート確認・ダウンロード・自己差し替え
//
// 通信は WinHTTP、ハッシュは BCrypt だけで行う（外部ライブラリなし）。
// ネットにつながらない・レート制限中などのときは、起動を邪魔しないよう静かに失敗する。
#include "AppUpdater.h"

#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <cstring>
#include <cwchar>
#include <thread>

namespace mcv {

namespace {

// 最新リリース（/releases/latest は下書きとプレリリースを除いた最新を返す）
constexpr wchar_t kLatestReleaseApi[] =
    L"https://api.github.com/repos/sepiosnatto/MultiCapView/releases/latest";
// API の応答と、ダウンロードする exe の上限（壊れた応答でメモリを食いつぶさないように）
constexpr size_t kMaxApiBytes = 4u * 1024u * 1024u;
constexpr size_t kMaxExeBytes = 256u * 1024u * 1024u;

// ---------------------------------------------------------------------------
// 文字列
// ---------------------------------------------------------------------------

std::wstring Utf8ToWide(std::string const& text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

bool EqualsIgnoreCase(std::wstring const& left, std::wstring const& right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t i = 0; i < left.size(); ++i) {
        wchar_t a = left[i];
        wchar_t b = right[i];
        if (a >= L'A' && a <= L'Z') {
            a = static_cast<wchar_t>(a - L'A' + L'a');
        }
        if (b >= L'A' && b <= L'Z') {
            b = static_cast<wchar_t>(b - L'A' + L'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

std::wstring FormatAppVersion(AppVersion const& version) {
    return std::to_wstring(version.major) + L"." + std::to_wstring(version.minor) + L"." +
           std::to_wstring(version.patch);
}

// ---------------------------------------------------------------------------
// ファイルとパス
// ---------------------------------------------------------------------------

std::wstring ExePath() {
    std::vector<wchar_t> buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(
        nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0) {
        return {};
    }
    return std::wstring(buffer.data(), length);
}

std::wstring DirectoryOf(std::wstring const& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return {};
    }
    return path.substr(0, pos);
}

std::wstring TempDirectory() {
    std::vector<wchar_t> buffer(32768, L'\0');
    const DWORD length = GetTempPathW(static_cast<DWORD>(buffer.size()), buffer.data());
    if (length == 0 || length >= buffer.size()) {
        return L".";
    }
    std::wstring result(buffer.data(), length);
    if (!result.empty() && result.back() != L'\\') {
        result.push_back(L'\\');
    }
    return result;
}

std::wstring FileNameOf(std::wstring const& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return path;
    }
    return path.substr(pos + 1);
}

// "." や ".." を含むパスを絶対パスへ正規化する。パス検証は必ず正規化後の形で行い、
// 「フォルダーの外を指す ..」のような細工で検証をすり抜けられないようにする。
std::wstring NormalizePath(std::wstring const& path) {
    if (path.empty()) {
        return {};
    }
    DWORD length = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (length == 0) {
        return {};
    }
    std::vector<wchar_t> buffer(length, L'\0');
    length = GetFullPathNameW(
        path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    std::wstring result(buffer.data(), length);
    // 短いファイル名（8.3 形式）のまま渡されても、長い形にそろえて比べられるようにする。
    // 対象が存在しないときは失敗するので、その場合はそのまま使う。
    const DWORD longLength = GetLongPathNameW(result.c_str(), nullptr, 0);
    if (longLength > 0) {
        std::vector<wchar_t> longBuffer(longLength, L'\0');
        const DWORD written = GetLongPathNameW(
            result.c_str(), longBuffer.data(), static_cast<DWORD>(longBuffer.size()));
        if (written > 0 && written < longBuffer.size()) {
            result.assign(longBuffer.data(), written);
        }
    }
    // \\?\ 付きで返ることがあるので、通常の形にそろえる。
    if (result.starts_with(L"\\\\?\\UNC\\")) {
        result = L"\\\\" + result.substr(8);
    } else if (result.starts_with(L"\\\\?\\")) {
        result = result.substr(4);
    }
    return result;
}

// exe の隣に置けないときに更新ファイルを置く %TEMP% 側のフォルダー。
std::wstring UpdateTempDirectory() {
    return NormalizePath(TempDirectory() + L"MultiCapView-update");
}

// --cleanup-update で消してよいファイルか。任意パスの削除に使われないよう、
// 自 exe のフォルダーか更新用の一時フォルダーにある、決まった名前の残骸だけに限る。
bool IsAllowedCleanupPath(std::wstring const& path) {
    const std::wstring normalized = NormalizePath(path);
    if (normalized.empty()) {
        return false;
    }
    static wchar_t const* const kNames[] = {
        L"MultiCapView.exe.new",
        L"MultiCapView.exe.new.sha256",
        L"MultiCapView.exe.failed",
    };
    bool nameOk = false;
    for (wchar_t const* name : kNames) {
        if (EqualsIgnoreCase(FileNameOf(normalized), name)) {
            nameOk = true;
            break;
        }
    }
    if (!nameOk) {
        return false;
    }
    const std::wstring directory = DirectoryOf(normalized);
    const std::wstring exeDirectory = DirectoryOf(NormalizePath(ExePath()));
    return EqualsIgnoreCase(directory, exeDirectory) ||
           EqualsIgnoreCase(directory, UpdateTempDirectory());
}

// その場所へファイルを作れるか（作れたファイルは消す）。Program Files などの
// 書き込み不可のフォルダーでは %TEMP% に落とすために使う。
bool CanWriteFile(std::wstring const& path) {
    HANDLE file = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(file);
    DeleteFileW(path.c_str());
    return true;
}

std::wstring FormatWin32Error(DWORD code) {
    wchar_t* message = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        code,
        0,
        reinterpret_cast<LPWSTR>(&message),
        0,
        nullptr);
    std::wstring result;
    if (length > 0 && message) {
        result.assign(message, length);
    }
    if (message) {
        LocalFree(message);
    }
    while (!result.empty() && (result.back() == L'\r' || result.back() == L'\n' || result.back() == L' ')) {
        result.pop_back();
    }
    if (result.empty()) {
        result = L"エラーコード " + std::to_wstring(code);
    }
    return result;
}

std::wstring DescribeWinHttpFailure(DWORD code) {
    switch (code) {
    case ERROR_WINHTTP_TIMEOUT:
        return L"接続がタイムアウトしました";
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        return L"サーバーの名前を解決できませんでした（インターネットに接続されていますか？）";
    case ERROR_WINHTTP_CANNOT_CONNECT:
        return L"サーバーに接続できませんでした（インターネットに接続されていますか？）";
    case ERROR_WINHTTP_CONNECTION_ERROR:
        return L"接続が切断されました";
    case ERROR_WINHTTP_SECURE_FAILURE:
        return L"HTTPS の証明書を確認できませんでした";
    case ERROR_WINHTTP_OPERATION_CANCELLED:
        return L"通信を中止しました";
    case ERROR_WINHTTP_INVALID_URL:
        return L"URL が正しくありません";
    default:
        return FormatWin32Error(code);
    }
}

// ---------------------------------------------------------------------------
// WinHTTP の小さなラッパー（GET のみ）
// ---------------------------------------------------------------------------

// 更新の取得先として許可するホスト。GitHub の API とリリースアセット
// （github.com から *.githubusercontent.com へリダイレクトされる）だけに限る。
// 応答やリダイレクト先が細工されていても、関係ないホストへは接続しない。
bool IsAllowedUpdateHost(std::wstring const& host) {
    if (host.empty() || host.front() == L'.' || host.back() == L'.') {
        return false;
    }
    if (EqualsIgnoreCase(host, L"github.com") ||
        EqualsIgnoreCase(host, L"api.github.com")) {
        return true;
    }
    constexpr wchar_t kSuffix[] = L".githubusercontent.com";
    constexpr size_t kSuffixLength = sizeof(kSuffix) / sizeof(wchar_t) - 1;
    if (host.size() <= kSuffixLength) {
        return false;
    }
    return EqualsIgnoreCase(host.substr(host.size() - kSuffixLength), kSuffix);
}

// リダイレクト先（Location）を絶対 URL に直す。相対指定にも一応対応する。
std::wstring ResolveRedirectUrl(
    std::wstring const& host, std::wstring const& path, std::wstring location) {
    const size_t fragment = location.find(L'#');
    if (fragment != std::wstring::npos) {
        location.resize(fragment);
    }
    if (location.find(L"://") != std::wstring::npos) {
        return location;
    }
    const std::wstring origin = L"https://" + host;
    if (location.starts_with(L"//")) {
        return L"https:" + location;
    }
    if (!location.empty() && location.front() == L'/') {
        return origin + location;
    }
    std::wstring basePath = path;
    const size_t query = basePath.find(L'?');
    if (query != std::wstring::npos) {
        basePath.resize(query);
    }
    if (!location.empty() && location.front() == L'?') {
        return origin + basePath + location;
    }
    const size_t slash = basePath.find_last_of(L'/');
    const std::wstring directory =
        slash == std::wstring::npos ? L"/" : basePath.substr(0, slash + 1);
    return origin + directory + location;
}

class HttpConnection {
public:
    HttpConnection() = default;
    ~HttpConnection() {
        if (m_request) {
            WinHttpCloseHandle(m_request);
        }
        if (m_session) {
            WinHttpCloseHandle(m_session);
        }
    }

    HttpConnection(HttpConnection const&) = delete;
    HttpConnection& operator=(HttpConnection const&) = delete;

    // https の URL へ接続して GET を送り、応答ヘッダーまで受け取る。
    // リダイレクトは WinHTTP に任せず手動で追う。任せるとリダイレクト先を
    // 検証できず、細工された応答で関係ないホストや http へ誘導されうるため。
    // 各ホップで https・許可ホスト・標準ポートを改めて確認する
    // （https から http への格下げも、ここで必ず弾かれる）。
    bool Open(std::wstring const& url, int receiveTimeoutMs, std::wstring& error) {
        const std::wstring userAgent = L"MultiCapView-Updater/" + CurrentAppVersion() +
                                       L" (+https://github.com/sepiosnatto/MultiCapView)";
        m_session = WinHttpOpen(
            userAgent.c_str(),
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
        if (!m_session) {
            error = L"通信の準備に失敗しました（" + FormatWin32Error(GetLastError()) + L"）";
            return false;
        }
        WinHttpSetTimeouts(m_session, 5000, 5000, 10000, receiveTimeoutMs);

        std::wstring currentUrl = url;
        for (int redirectCount = 0;; ++redirectCount) {
            URL_COMPONENTS components{};
            components.dwStructSize = static_cast<DWORD>(sizeof(components));
            components.dwSchemeLength = static_cast<DWORD>(-1);
            components.dwHostNameLength = static_cast<DWORD>(-1);
            components.dwUserNameLength = static_cast<DWORD>(-1);
            components.dwPasswordLength = static_cast<DWORD>(-1);
            components.dwUrlPathLength = static_cast<DWORD>(-1);
            components.dwExtraInfoLength = static_cast<DWORD>(-1);
            if (!WinHttpCrackUrl(
                    currentUrl.c_str(), static_cast<DWORD>(currentUrl.size()), 0, &components)) {
                error = L"URL を解釈できませんでした";
                return false;
            }
            if (components.nScheme != INTERNET_SCHEME_HTTPS) {
                error = L"https 以外の URL には対応していません";
                return false;
            }
            const std::wstring host =
                components.lpszHostName && components.dwHostNameLength > 0
                    ? std::wstring(components.lpszHostName, components.dwHostNameLength)
                    : std::wstring{};
            if (!IsAllowedUpdateHost(host) || components.dwUserNameLength > 0 ||
                components.dwPasswordLength > 0 ||
                components.nPort != INTERNET_DEFAULT_HTTPS_PORT) {
                error = L"許可されていない取得先です（" + host + L"）";
                return false;
            }
            std::wstring path =
                components.lpszUrlPath && components.dwUrlPathLength > 0
                    ? std::wstring(components.lpszUrlPath, components.dwUrlPathLength)
                    : std::wstring{};
            if (components.dwExtraInfoLength > 0 && components.lpszExtraInfo) {
                path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
            }
            const size_t fragment = path.find(L'#');
            if (fragment != std::wstring::npos) {
                path.resize(fragment);
            }
            if (path.empty()) {
                path = L"/";
            }

            HINTERNET connection = WinHttpConnect(m_session, host.c_str(), components.nPort, 0);
            if (!connection) {
                error = L"サーバーに接続できませんでした（" + FormatWin32Error(GetLastError()) + L"）";
                return false;
            }
            m_request = WinHttpOpenRequest(
                connection,
                L"GET",
                path.c_str(),
                nullptr,
                WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES,
                WINHTTP_FLAG_SECURE);
            WinHttpCloseHandle(connection);
            if (!m_request) {
                error = L"通信の要求を作れませんでした（" + FormatWin32Error(GetLastError()) + L"）";
                return false;
            }

            // リダイレクトは追わせない（上記のとおり手動で追って検証する）。
            DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            WinHttpSetOption(
                m_request,
                WINHTTP_OPTION_REDIRECT_POLICY,
                &redirectPolicy,
                static_cast<DWORD>(sizeof(redirectPolicy)));

            const std::wstring headers =
                L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
            WinHttpAddRequestHeaders(
                m_request,
                headers.c_str(),
                static_cast<DWORD>(-1),
                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

            if (!WinHttpSendRequest(
                    m_request,
                    WINHTTP_NO_ADDITIONAL_HEADERS,
                    0,
                    WINHTTP_NO_REQUEST_DATA,
                    0,
                    0,
                    0)) {
                error = L"通信を送れませんでした（" + DescribeWinHttpFailure(GetLastError()) + L"）";
                return false;
            }
            if (!WinHttpReceiveResponse(m_request, nullptr)) {
                error = L"応答を受け取れませんでした（" + DescribeWinHttpFailure(GetLastError()) + L"）";
                return false;
            }

            DWORD status = 0;
            if (!QueryStatusCode(m_request, status, error)) {
                return false;
            }
            if (status != 301 && status != 302 && status != 303 && status != 307 &&
                status != 308) {
                return true;
            }
            if (redirectCount >= 5) {
                error = L"リダイレクトが多すぎます";
                return false;
            }
            std::wstring location;
            if (!QueryLocationHeader(m_request, location)) {
                error = L"リダイレクト先が分かりませんでした";
                return false;
            }
            currentUrl = ResolveRedirectUrl(host, path, location);
            WinHttpCloseHandle(m_request);
            m_request = nullptr;
        }
    }

    HINTERNET Request() const noexcept { return m_request; }

private:
    static bool QueryStatusCode(HINTERNET request, DWORD& status, std::wstring& error) {
        DWORD value = 0;
        DWORD size = static_cast<DWORD>(sizeof(value));
        if (!WinHttpQueryHeaders(
                request,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &value,
                &size,
                WINHTTP_NO_HEADER_INDEX)) {
            error = L"HTTP の応答コードを読み取れませんでした";
            return false;
        }
        status = value;
        return true;
    }

    static bool QueryLocationHeader(HINTERNET request, std::wstring& location) {
        DWORD size = 0;
        WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_LOCATION,
            WINHTTP_HEADER_NAME_BY_INDEX,
            nullptr,
            &size,
            WINHTTP_NO_HEADER_INDEX);
        if (size == 0) {
            return false;
        }
        std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 1, L'\0');
        if (!WinHttpQueryHeaders(
                request,
                WINHTTP_QUERY_LOCATION,
                WINHTTP_HEADER_NAME_BY_INDEX,
                buffer.data(),
                &size,
                WINHTTP_NO_HEADER_INDEX)) {
            return false;
        }
        location = buffer.data();
        return !location.empty();
    }

    HINTERNET m_session = nullptr;
    HINTERNET m_request = nullptr;
};

bool QueryStatusCode(HINTERNET request, DWORD& status, std::wstring& error) {
    DWORD value = 0;
    DWORD size = static_cast<DWORD>(sizeof(value));
    if (!WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &value,
            &size,
            WINHTTP_NO_HEADER_INDEX)) {
        error = L"HTTP の応答コードを読み取れませんでした";
        return false;
    }
    status = value;
    return true;
}

std::wstring DescribeHttpStatus(DWORD status) {
    switch (status) {
    case 403:
        return L"GitHub の API の利用回数が上限に達しました（しばらく待ってからもう一度お試しください）";
    case 404:
        return L"リリースが見つかりませんでした（HTTP 404）";
    case 500:
    case 502:
    case 503:
        return L"GitHub 側で問題が起きています（時間をおいてもう一度お試しください）";
    default:
        return L"GitHub から予期しない応答がありました（HTTP " + std::to_wstring(status) + L"）";
    }
}

bool ReadResponseBody(HINTERNET request, size_t maxBytes, std::string& body, std::wstring& error) {
    body.clear();
    std::vector<char> buffer(16384);
    for (;;) {
        DWORD read = 0;
        if (!WinHttpReadData(
                request, buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            error = L"応答の読み取りに失敗しました（" + DescribeWinHttpFailure(GetLastError()) + L"）";
            return false;
        }
        if (read == 0) {
            return true;
        }
        if (body.size() + read > maxBytes) {
            error = L"応答が大きすぎます";
            return false;
        }
        body.append(buffer.data(), read);
    }
}

bool HttpGetToString(
    std::wstring const& url, size_t maxBytes, std::string& body, std::wstring& error) {
    HttpConnection connection;
    if (!connection.Open(url, 15000, error)) {
        return false;
    }
    DWORD status = 0;
    if (!QueryStatusCode(connection.Request(), status, error)) {
        return false;
    }
    if (status != 200) {
        error = DescribeHttpStatus(status);
        return false;
    }
    return ReadResponseBody(connection.Request(), maxBytes, body, error);
}

bool HttpDownloadToFile(
    std::wstring const& url,
    std::wstring const& path,
    std::atomic<uint64_t>& received,
    std::atomic<uint64_t>& total,
    std::atomic<bool> const& cancel,
    std::wstring& error) {
    HttpConnection connection;
    if (!connection.Open(url, 30000, error)) {
        return false;
    }
    DWORD status = 0;
    if (!QueryStatusCode(connection.Request(), status, error)) {
        return false;
    }
    if (status != 200) {
        error = DescribeHttpStatus(status);
        return false;
    }

    // 全体の大きさ（分からなければ 0 のまま）
    DWORD64 contentLength = 0;
    DWORD lengthSize = static_cast<DWORD>(sizeof(contentLength));
    if (WinHttpQueryHeaders(
            connection.Request(),
            WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER64,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &contentLength,
            &lengthSize,
            WINHTTP_NO_HEADER_INDEX)) {
        total.store(static_cast<uint64_t>(contentLength));
    }

    HANDLE file = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = L"ダウンロードしたファイルを保存できませんでした（" + FormatWin32Error(GetLastError()) + L"）";
        return false;
    }

    bool ok = true;
    uint64_t writtenTotal = 0;
    std::vector<char> buffer(65536);
    for (;;) {
        if (cancel.load()) {
            error = L"ダウンロードを中止しました";
            ok = false;
            break;
        }
        DWORD read = 0;
        if (!WinHttpReadData(
                connection.Request(), buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            error = L"ダウンロードに失敗しました（" + DescribeWinHttpFailure(GetLastError()) + L"）";
            ok = false;
            break;
        }
        if (read == 0) {
            break;
        }
        if (writtenTotal + read > kMaxExeBytes) {
            error = L"ダウンロードするファイルが大きすぎます";
            ok = false;
            break;
        }
        DWORD written = 0;
        if (!WriteFile(file, buffer.data(), read, &written, nullptr) || written != read) {
            error = L"ダウンロードしたファイルを書き込めませんでした（" + FormatWin32Error(GetLastError()) + L"）";
            ok = false;
            break;
        }
        writtenTotal += read;
        received.store(writtenTotal);
    }
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(path.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// JSON（必要なところだけ読む小さなスキャナー）
// ---------------------------------------------------------------------------

size_t SkipSpaces(std::string const& text, size_t pos) {
    while (pos < text.size()) {
        const char c = text[pos];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
        ++pos;
    }
    return pos;
}

void AppendUtf8(std::string& out, unsigned int codePoint) {
    if (codePoint <= 0x7Fu) {
        out.push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    } else if (codePoint <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    }
}

bool HexValue(char c, unsigned int& value) {
    if (c >= '0' && c <= '9') {
        value = static_cast<unsigned int>(c - '0');
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        value = static_cast<unsigned int>(c - 'a' + 10);
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        value = static_cast<unsigned int>(c - 'A' + 10);
        return true;
    }
    return false;
}

// pos は開き引用符を指す。endPos は閉じ引用符の次を返す。
bool ParseJsonString(std::string const& text, size_t pos, std::string& out, size_t& endPos) {
    out.clear();
    if (pos >= text.size() || text[pos] != '"') {
        return false;
    }
    ++pos;
    while (pos < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[pos]);
        if (c == '"') {
            endPos = pos + 1;
            return true;
        }
        if (c == '\\') {
            ++pos;
            if (pos >= text.size()) {
                return false;
            }
            const char escape = text[pos];
            switch (escape) {
            case '"':
                out.push_back('"');
                break;
            case '\\':
                out.push_back('\\');
                break;
            case '/':
                out.push_back('/');
                break;
            case 'b':
                out.push_back('\b');
                break;
            case 'f':
                out.push_back('\f');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'u': {
                if (pos + 4 >= text.size()) {
                    return false;
                }
                unsigned int codePoint = 0;
                for (size_t i = 1; i <= 4; ++i) {
                    unsigned int value = 0;
                    if (!HexValue(text[pos + i], value)) {
                        return false;
                    }
                    codePoint = (codePoint << 4) | value;
                }
                pos += 4;
                // サロゲートペア（U+10000 以上）
                if (codePoint >= 0xD800u && codePoint <= 0xDBFFu && pos + 6 < text.size() &&
                    text[pos + 1] == '\\' && text[pos + 2] == 'u') {
                    unsigned int low = 0;
                    bool lowOk = true;
                    for (size_t i = 3; i <= 6; ++i) {
                        unsigned int value = 0;
                        if (!HexValue(text[pos + i], value)) {
                            lowOk = false;
                            break;
                        }
                        low = (low << 4) | value;
                    }
                    if (lowOk && low >= 0xDC00u && low <= 0xDFFFu) {
                        codePoint = 0x10000u + ((codePoint - 0xD800u) << 10) + (low - 0xDC00u);
                        pos += 6;
                    }
                }
                AppendUtf8(out, codePoint);
                break;
            }
            default:
                return false;
            }
            ++pos;
            continue;
        }
        out.push_back(static_cast<char>(c));
        ++pos;
    }
    return false;
}

// 開き括弧の位置から、対応する閉じ括弧の位置を返す（文字列の中の括弧は数えない）。
size_t FindMatching(std::string const& text, size_t openPos, char openChar, char closeChar) {
    int depth = 0;
    bool inString = false;
    bool escaped = false;
    for (size_t i = openPos; i < text.size(); ++i) {
        const char c = text[i];
        if (inString) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                inString = false;
            }
            continue;
        }
        if (c == '"') {
            inString = true;
        } else if (c == openChar) {
            ++depth;
        } else if (c == closeChar) {
            --depth;
            if (depth == 0) {
                return i;
            }
        }
    }
    return std::string::npos;
}

// "key": "値" を取り出す（値が文字列でなければ false）。begin〜end の範囲だけを見る。
bool FindJsonStringField(
    std::string const& json,
    std::string const& key,
    size_t begin,
    size_t end,
    std::string& value) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = begin;
    while (pos < json.size()) {
        pos = json.find(needle, pos);
        if (pos == std::string::npos) {
            return false;
        }
        if (end != std::string::npos && pos + needle.size() > end) {
            return false;
        }
        size_t cursor = SkipSpaces(json, pos + needle.size());
        if (cursor < json.size() && json[cursor] == ':') {
            cursor = SkipSpaces(json, cursor + 1);
            if (cursor < json.size() && json[cursor] == '"') {
                size_t stringEnd = 0;
                if (ParseJsonString(json, cursor, value, stringEnd) &&
                    (end == std::string::npos || stringEnd <= end)) {
                    return true;
                }
            }
            return false;
        }
        pos += needle.size();
    }
    return false;
}

void ParseAssets(std::string const& json, UpdateRelease& release) {
    const size_t assetsKey = json.find("\"assets\"");
    if (assetsKey == std::string::npos) {
        return;
    }
    const size_t arrayStart = json.find('[', assetsKey);
    if (arrayStart == std::string::npos) {
        return;
    }
    const size_t arrayEnd = FindMatching(json, arrayStart, '[', ']');
    if (arrayEnd == std::string::npos) {
        return;
    }

    size_t cursor = arrayStart + 1;
    while (cursor < arrayEnd) {
        const size_t objectStart = json.find('{', cursor);
        if (objectStart == std::string::npos || objectStart > arrayEnd) {
            break;
        }
        const size_t objectEnd = FindMatching(json, objectStart, '{', '}');
        if (objectEnd == std::string::npos) {
            break;
        }
        std::string name;
        std::string url;
        if (FindJsonStringField(json, "name", objectStart, objectEnd, name) &&
            FindJsonStringField(json, "browser_download_url", objectStart, objectEnd, url)) {
            if (name == "MultiCapView.exe") {
                release.exeUrl = Utf8ToWide(url);
            } else if (name == "MultiCapView.exe.sha256") {
                release.sha256Url = Utf8ToWide(url);
            }
        }
        cursor = objectEnd + 1;
    }
}

bool ParseReleaseJson(std::string const& json, UpdateRelease& release, std::wstring& error) {
    std::string tag;
    if (!FindJsonStringField(json, "tag_name", 0, std::string::npos, tag) || tag.empty()) {
        error = L"リリース情報を読み取れませんでした";
        return false;
    }
    const std::optional<AppVersion> parsed = ParseAppVersion(Utf8ToWide(tag));
    if (!parsed) {
        error = L"リリースのタグ名（" + Utf8ToWide(tag) + L"）をバージョンとして読めませんでした";
        return false;
    }

    release = UpdateRelease{};
    release.tagName = Utf8ToWide(tag);
    release.version = FormatAppVersion(*parsed);

    std::string value;
    if (FindJsonStringField(json, "name", 0, std::string::npos, value)) {
        release.title = Utf8ToWide(value);
    }
    if (release.title.empty()) {
        release.title = release.tagName;
    }
    if (FindJsonStringField(json, "html_url", 0, std::string::npos, value)) {
        release.htmlUrl = Utf8ToWide(value);
    }
    if (FindJsonStringField(json, "body", 0, std::string::npos, value)) {
        release.notes = Utf8ToWide(value);
    }
    ParseAssets(json, release);
    release.hasAssets = !release.exeUrl.empty() && !release.sha256Url.empty();
    return true;
}

bool FetchLatestRelease(std::wstring const& apiUrl, UpdateRelease& release, std::wstring& error) {
    std::string json;
    if (!HttpGetToString(apiUrl, kMaxApiBytes, json, error)) {
        return false;
    }
    return ParseReleaseJson(json, release, error);
}

// ---------------------------------------------------------------------------
// SHA-256（BCrypt）
// ---------------------------------------------------------------------------

bool ComputeFileSha256(std::wstring const& path, std::string& hex, std::wstring& error) {
    hex.clear();

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    HANDLE file = INVALID_HANDLE_VALUE;
    std::vector<UCHAR> hashObject;

    auto cleanup = [&]() {
        if (hash) {
            BCryptDestroyHash(hash);
            hash = nullptr;
        }
        if (algorithm) {
            BCryptCloseAlgorithmProvider(algorithm, 0);
            algorithm = nullptr;
        }
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
    };

    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        error = L"SHA-256 の計算を開始できませんでした";
        cleanup();
        return false;
    }
    DWORD objectLength = 0;
    DWORD resultLength = 0;
    if (BCryptGetProperty(
            algorithm,
            BCRYPT_OBJECT_LENGTH,
            reinterpret_cast<PUCHAR>(&objectLength),
            static_cast<ULONG>(sizeof(objectLength)),
            &resultLength,
            0) < 0) {
        error = L"SHA-256 の準備に失敗しました";
        cleanup();
        return false;
    }
    hashObject.resize(objectLength);
    if (BCryptCreateHash(
            algorithm,
            &hash,
            hashObject.empty() ? nullptr : hashObject.data(),
            objectLength,
            nullptr,
            0,
            0) < 0) {
        error = L"SHA-256 の準備に失敗しました";
        cleanup();
        return false;
    }

    file = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = L"ダウンロードしたファイルを開けませんでした（" + FormatWin32Error(GetLastError()) + L"）";
        cleanup();
        return false;
    }

    std::vector<UCHAR> buffer(65536);
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
            error = L"ダウンロードしたファイルを読めませんでした（" + FormatWin32Error(GetLastError()) + L"）";
            cleanup();
            return false;
        }
        if (read == 0) {
            break;
        }
        if (BCryptHashData(hash, buffer.data(), read, 0) < 0) {
            error = L"SHA-256 の計算に失敗しました";
            cleanup();
            return false;
        }
    }

    UCHAR digest[32] = {};
    if (BCryptFinishHash(hash, digest, static_cast<ULONG>(sizeof(digest)), 0) < 0) {
        error = L"SHA-256 の計算に失敗しました";
        cleanup();
        return false;
    }
    cleanup();

    static wchar_t const* const kHexDigits = L"0123456789abcdef";
    hex.reserve(sizeof(digest) * 2);
    for (UCHAR byte : digest) {
        hex.push_back(static_cast<char>(kHexDigits[byte >> 4]));
        hex.push_back(static_cast<char>(kHexDigits[byte & 0x0Fu]));
    }
    return true;
}

// ".sha256" ファイルの中身（"<64 桁のハッシュ>  MultiCapView.exe"）からハッシュだけを取り出す。
std::string NormalizeSha256Text(std::string const& text) {
    std::string hex;
    for (char c : text) {
        unsigned int value = 0;
        if (HexValue(c, value)) {
            hex.push_back(c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c);
            if (hex.size() == 64) {
                break;
            }
        } else if (!hex.empty()) {
            break;
        }
    }
    return hex;
}

// ---------------------------------------------------------------------------
// 更新後の差し替え（MultiCapView.exe.new --apply-update <PID> "<exe>"）
// ---------------------------------------------------------------------------

DWORD ParseProcessId(std::wstring const& text) {
    if (text.empty()) {
        return 0;
    }
    DWORD value = 0;
    for (wchar_t c : text) {
        if (c < L'0' || c > L'9') {
            return 0;
        }
        const DWORD digit = static_cast<DWORD>(c - L'0');
        if (value > (MAXDWORD - digit) / 10) {
            return 0;
        }
        value = value * 10 + digit;
    }
    return value;
}

// 小さなテキストファイル（.sha256）を読む。大きすぎるものは読まない。
bool ReadSmallTextFile(std::wstring const& path, std::string& text) {
    text.clear();
    HANDLE file = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    char buffer[4096];
    bool ok = true;
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(file, buffer, static_cast<DWORD>(sizeof(buffer)), &read, nullptr)) {
            ok = false;
            break;
        }
        if (read == 0) {
            break;
        }
        if (text.size() + read > 64u * 1024u) {
            ok = false;
            break;
        }
        text.append(buffer, read);
    }
    CloseHandle(file);
    return ok;
}

// 適用直前の再検証。ダウンロード時の検証から差し替えまでの間に
// MultiCapView.exe.new が書き換えられていないか、隣の .sha256 と照合し直す。
// （.sha256 自体の真正性までは保証しない。あくまで改変・破損の検出。）
bool VerifyDownloadedExe(std::wstring const& workerExe, std::wstring& error) {
    std::string shaText;
    if (!ReadSmallTextFile(workerExe + L".sha256", shaText)) {
        error = L"検証用のファイル（MultiCapView.exe.new.sha256）が見つかりませんでした";
        return false;
    }
    const std::string expected = NormalizeSha256Text(shaText);
    if (expected.size() != 64) {
        error = L"検証用のファイル（MultiCapView.exe.new.sha256）を読めませんでした";
        return false;
    }
    // "<ハッシュ>  MultiCapView.exe" の形でファイル名が書かれていれば、対象名も照合する。
    // ハッシュの位置まで進める（先頭の空白などは NormalizeSha256Text と同様に読み飛ばす）。
    size_t pos = 0;
    while (pos < shaText.size()) {
        unsigned int value = 0;
        if (!HexValue(shaText[pos], value)) {
            ++pos;
            continue;
        }
        const size_t runBegin = pos;
        while (pos < shaText.size() && HexValue(shaText[pos], value)) {
            ++pos;
        }
        if (pos - runBegin >= 64) {
            break;
        }
    }
    while (pos < shaText.size() &&
           (shaText[pos] == ' ' || shaText[pos] == '\t' || shaText[pos] == '*')) {
        ++pos;
    }
    const size_t nameBegin = pos;
    while (pos < shaText.size() && shaText[pos] != ' ' && shaText[pos] != '\t' &&
           shaText[pos] != '\r' && shaText[pos] != '\n') {
        ++pos;
    }
    if (pos > nameBegin) {
        const std::wstring namedFile =
            FileNameOf(Utf8ToWide(shaText.substr(nameBegin, pos - nameBegin)));
        if (!EqualsIgnoreCase(namedFile, L"MultiCapView.exe")) {
            error = L"検証用のファイルが指す対象（" + namedFile + L"）が想定と違います";
            return false;
        }
    }

    std::string actual;
    if (!ComputeFileSha256(workerExe, actual, error)) {
        return false;
    }
    if (actual.size() != expected.size() ||
        !std::equal(expected.begin(), expected.end(), actual.begin())) {
        error = L"更新ファイルの SHA-256 が一致しませんでした";
        return false;
    }
    return true;
}

// ウイルス対策ソフトなどが一瞬ファイルを掴むことがあるので、少しリトライする。
bool MoveFileWithRetry(
    std::wstring const& source, std::wstring const& destination, DWORD flags) {
    for (int attempt = 0; attempt < 40; ++attempt) {
        if (MoveFileExW(source.c_str(), destination.c_str(), flags)) {
            return true;
        }
        if (attempt + 1 < 40) {
            Sleep(250);
        }
    }
    return false;
}

bool CopyFileWithRetry(std::wstring const& source, std::wstring const& destination) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (CopyFileW(source.c_str(), destination.c_str(), FALSE)) {
            return true;
        }
        if (attempt + 1 < 20) {
            Sleep(250);
        }
    }
    return false;
}

bool DeleteFileWithRetry(std::wstring const& path) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) {
            return true;
        }
        if (attempt + 1 < 20) {
            Sleep(250);
        }
    }
    return false;
}

// exe を起動する。パスに引用符は含まれない（Windows のファイル名に使えない）前提で囲む。
bool LaunchExe(
    std::wstring const& exePath, std::wstring const& arguments, PROCESS_INFORMATION& process) {
    std::wstring commandLine = L"\"" + exePath + L"\"";
    if (!arguments.empty()) {
        commandLine += L" " + arguments;
    }
    std::vector<wchar_t> buffer(commandLine.begin(), commandLine.end());
    buffer.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = static_cast<DWORD>(sizeof(startup));
    process = PROCESS_INFORMATION{};
    const std::wstring workingDirectory = DirectoryOf(exePath);
    return CreateProcessW(
               exePath.c_str(),
               buffer.data(),
               nullptr,
               nullptr,
               FALSE,
               0,
               nullptr,
               workingDirectory.empty() ? nullptr : workingDirectory.c_str(),
               &startup,
               &process) != FALSE;
}

void CloseProcessHandles(PROCESS_INFORMATION& process) {
    if (process.hThread) {
        CloseHandle(process.hThread);
        process.hThread = nullptr;
    }
    if (process.hProcess) {
        CloseHandle(process.hProcess);
        process.hProcess = nullptr;
    }
}

std::wstring CleanupArgument(std::wstring const& path) {
    return L"--cleanup-update \"" + path + L"\"";
}

void ShowUpdateMessage(std::wstring const& text, UINT icon) {
    MessageBoxW(nullptr, text.c_str(), L"MultiCapView (MCV)", MB_OK | icon);
}

// 旧版を起動し直す。起動できなければ手動起動を案内する。
bool RelaunchExe(std::wstring const& exePath, std::wstring const& arguments) {
    PROCESS_INFORMATION process{};
    if (!LaunchExe(exePath, arguments, process)) {
        ShowUpdateMessage(
            L"MultiCapView を起動し直せませんでした。\n"
            L"お手数ですが、MultiCapView.exe をダブルクリックして起動してください。",
            MB_ICONERROR);
        return false;
    }
    CloseProcessHandles(process);
    return true;
}

// 差し替えに失敗した／新版が起動直後に落ちたときに、.bak の旧版へ戻す。
// 実行中の exe（この差し替え役自身の実体でもある）は上書きできないことがあるので、
// まず .failed へ退避（名前変更は実行中でもできる）してから .bak を戻す。
bool RollbackUpdate(std::wstring const& targetExe, std::wstring const& backupExe) {
    const std::wstring failedExe = targetExe + L".failed";
    DeleteFileWithRetry(failedExe);
    if (!MoveFileWithRetry(targetExe, failedExe, MOVEFILE_REPLACE_EXISTING)) {
        // 退避できなくても、直接上書きで戻せるか試す。
        return MoveFileWithRetry(
            backupExe, targetExe, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
    }
    return MoveFileWithRetry(
        backupExe, targetExe, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
}

// 終了コード: 0=更新成功、2=更新せず旧版のまま、3=手動対応が必要、4=旧版を起動し直せなかった。
int ApplyUpdateWorker(std::wstring const& targetArg, std::wstring const& pidText) {
    // 任意パスの上書きに使われないよう、対象と差し替え役の名前・場所を限定する。
    // 対象は MultiCapView.exe、差し替え役（自 exe）は同じフォルダーか更新用の一時
    // フォルダーにある MultiCapView.exe.new でなければならない。
    const std::wstring workerExe = NormalizePath(ExePath());
    const std::wstring targetExe = NormalizePath(targetArg);
    const DWORD processId = ParseProcessId(pidText);
    const bool workerOk = !workerExe.empty() &&
                          EqualsIgnoreCase(FileNameOf(workerExe), L"MultiCapView.exe.new") &&
                          (EqualsIgnoreCase(DirectoryOf(workerExe), DirectoryOf(targetExe)) ||
                           EqualsIgnoreCase(DirectoryOf(workerExe), UpdateTempDirectory()));
    const bool targetOk = !targetExe.empty() &&
                          EqualsIgnoreCase(FileNameOf(targetExe), L"MultiCapView.exe");
    if (!workerOk || !targetOk || processId == 0 || processId == GetCurrentProcessId()) {
        ShowUpdateMessage(
            L"更新を適用できませんでした（対象ファイルが想定と違います）。\n"
            L"MultiCapView.exe の名前を変えている場合は、元の名前に戻してから"
            L"もう一度「今すぐ更新」を試してください。",
            MB_ICONWARNING);
        return 2;
    }

    // 元の MultiCapView が終わるまで待つ。終わらなければ差し替えずに中止する
    // （元のプロセスが生きているので、起動し直しもしない）。
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, processId);
    if (process) {
        const DWORD waitResult = WaitForSingleObject(process, 120000);
        CloseHandle(process);
        if (waitResult != WAIT_OBJECT_0) {
            ShowUpdateMessage(
                L"元の MultiCapView が終了しなかったため、更新を中止しました。",
                MB_ICONWARNING);
            return 2;
        }
    }

    // 差し替えの直前に、更新ファイルが検証済みのものと同一か照合し直す。
    std::wstring verifyError;
    if (!VerifyDownloadedExe(workerExe, verifyError)) {
        ShowUpdateMessage(
            L"更新を中止しました。\n" + verifyError +
                L"。\nお手数ですが、もう一度「今すぐ更新」を試してください。",
            MB_ICONWARNING);
        return RelaunchExe(targetExe, L"") ? 2 : 4;
    }

    // 旧版を .bak へ退避してから差し替える。新版が起動直後に落ちたら戻せるように。
    // 退避はコピーで行い、対象 exe が存在しない瞬間を作らない。
    const std::wstring backupExe = targetExe + L".bak";
    const bool targetExists =
        GetFileAttributesW(targetExe.c_str()) != INVALID_FILE_ATTRIBUTES;
    bool hasBackup = false;
    if (targetExists) {
        DeleteFileWithRetry(backupExe);
        hasBackup = CopyFileWithRetry(targetExe, backupExe);
        if (!hasBackup) {
            ShowUpdateMessage(
                L"更新前のファイルを退避できなかったため、更新を中止しました。\n"
                L"MultiCapView.exe を書き込みできるフォルダー（ドキュメントなど）に置いてから、"
                L"もう一度「今すぐ更新」を試してください。",
                MB_ICONWARNING);
            return RelaunchExe(targetExe, L"") ? 2 : 4;
        }
    }

    const bool moved = MoveFileWithRetry(
        workerExe, targetExe, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);

    // 検証用の .sha256 は用済みなので消す（どちらの場所に残っていても）。
    DeleteFileW((workerExe + L".sha256").c_str());
    DeleteFileW((targetExe + L".new.sha256").c_str());

    if (!moved) {
        if (hasBackup) {
            DeleteFileWithRetry(backupExe);
        }
        if (!targetExists) {
            ShowUpdateMessage(
                L"MultiCapView の更新に失敗しました。\n"
                L"お手数ですが、GitHub の Releases から最新版をダウンロードし直してください。",
                MB_ICONERROR);
            return 3;
        }
        // 上書きできなかった（Program Files など書き込み権限の無い場所）。
        // 元の exe はそのまま残っているので、理由を伝えて起動し直す。
        ShowUpdateMessage(
            L"更新ファイルを置き換えられませんでした。\n"
            L"MultiCapView.exe を書き込みできるフォルダー（ドキュメントなど）に置いてから、"
            L"もう一度「今すぐ更新」を試してください。",
            MB_ICONWARNING);
        return RelaunchExe(targetExe, L"") ? 2 : 4;
    }

    // 新版を起動し、起動直後に落ちないか少し見届ける。
    // 5 秒生きていれば起動成功とみなして .bak を消す。逆に 5 秒以内に
    // 自分で閉じた場合も「落ちた」とみなして旧版へ戻る（割り切り）。
    PROCESS_INFORMATION newProcess{};
    const bool started = LaunchExe(targetExe, CleanupArgument(workerExe + L".sha256"), newProcess);
    const DWORD waitResult =
        started ? WaitForSingleObject(newProcess.hProcess, 5000) : WAIT_FAILED;
    if (started) {
        CloseProcessHandles(newProcess);
    }
    if (waitResult == WAIT_TIMEOUT) {
        if (hasBackup) {
            DeleteFileWithRetry(backupExe);
        }
        return 0;
    }

    // 起動できない／起動直後に終了した。新版を .failed へ退避して旧版へ戻す。
    if (!hasBackup || !RollbackUpdate(targetExe, backupExe)) {
        ShowUpdateMessage(
            hasBackup
                ? L"新しいバージョンが起動しませんでした。旧バージョンへの復旧にも失敗したため、\n"
                  L"MultiCapView.exe.bak を MultiCapView.exe に名前変更して起動してください。"
                : L"新しいバージョンが起動しませんでした。\n"
                  L"お手数ですが、GitHub の Releases から最新版をダウンロードし直してください。",
            MB_ICONERROR);
        return 3;
    }
    const bool relaunched = RelaunchExe(
        targetExe,
        CleanupArgument(targetExe + L".failed") + L" " +
            CleanupArgument(workerExe + L".sha256"));
    ShowUpdateMessage(
        L"新しいバージョンが起動直後に終了したため、旧バージョンに戻しました。",
        MB_ICONWARNING);
    return relaunched ? 2 : 4;
}

} // namespace

// ---------------------------------------------------------------------------
// バージョンの比較
// ---------------------------------------------------------------------------

std::optional<AppVersion> ParseAppVersion(std::wstring const& text) {
    size_t pos = 0;
    while (pos < text.size() && (text[pos] == L' ' || text[pos] == L'\t')) {
        ++pos;
    }
    if (pos < text.size() && (text[pos] == L'v' || text[pos] == L'V')) {
        ++pos;
    }

    int values[3] = { 0, 0, 0 };
    int parts = 0;
    while (parts < 3) {
        const size_t start = pos;
        long value = 0;
        while (pos < text.size() && text[pos] >= L'0' && text[pos] <= L'9') {
            value = value * 10 + static_cast<long>(text[pos] - L'0');
            if (value > 100000) {
                return std::nullopt;
            }
            ++pos;
        }
        if (pos == start) {
            break;
        }
        values[parts] = static_cast<int>(value);
        ++parts;
        if (pos < text.size() && text[pos] == L'.') {
            ++pos;
            continue;
        }
        break;
    }
    if (parts == 0) {
        return std::nullopt;
    }
    return AppVersion{ values[0], values[1], values[2] };
}

bool IsNewerVersion(std::wstring const& candidate, std::wstring const& current) {
    const std::optional<AppVersion> next = ParseAppVersion(candidate);
    if (!next) {
        return false;
    }
    AppVersion now{};
    if (const std::optional<AppVersion> parsedNow = ParseAppVersion(current)) {
        now = *parsedNow;
    }
    if (next->major != now.major) {
        return next->major > now.major;
    }
    if (next->minor != now.minor) {
        return next->minor > now.minor;
    }
    return next->patch > now.patch;
}

std::wstring CurrentAppVersion() {
    return std::wstring(kAppVersionWide);
}

// ---------------------------------------------------------------------------
// 状態
// ---------------------------------------------------------------------------

struct AppUpdater::SharedState {
    mutable std::mutex mutex;

    CheckStatus checkStatus = CheckStatus::Idle;
    UpdateRelease release;
    std::wstring checkError;
    bool checkResultReady = false;

    DownloadStatus downloadStatus = DownloadStatus::Idle;
    std::wstring downloadError;
    std::atomic<uint64_t> downloadReceived{ 0 };
    std::atomic<uint64_t> downloadTotal{ 0 };
    std::atomic<bool> cancelDownload{ false };

    std::wstring workerExePath; // MultiCapView.exe.new の実際の場所
    std::wstring targetExePath; // 差し替える MultiCapView.exe
};

AppUpdater::AppUpdater() : m_state(std::make_shared<SharedState>()) {}

AppUpdater::~AppUpdater() {
    // 終了を待たずに抜ける（待つとダウンロード中に閉じたとき固まる）。
    // 状態は shared_ptr でスレッド側が持っているので、破棄後も安全に終われる。
    m_state->cancelDownload.store(true);
    if (m_checkThread.joinable()) {
        m_checkThread.detach();
    }
    if (m_downloadThread.joinable()) {
        m_downloadThread.detach();
    }
}

bool AppUpdater::StartCheck() {
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (m_state->checkStatus == CheckStatus::Checking) {
            return false;
        }
        m_state->checkStatus = CheckStatus::Checking;
        m_state->checkResultReady = false;
        m_state->checkError.clear();
    }
    if (m_checkThread.joinable()) {
        m_checkThread.join();
    }
    m_checkThread = std::thread(&AppUpdater::CheckWorker, m_state, std::wstring(kLatestReleaseApi));
    return true;
}

bool AppUpdater::IsChecking() const {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->checkStatus == CheckStatus::Checking;
}

AppUpdater::CheckStatus AppUpdater::Status() const {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->checkStatus;
}

bool AppUpdater::TakeCheckResult(
    CheckStatus& status, UpdateRelease& release, std::wstring& error) {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (!m_state->checkResultReady || m_state->checkStatus == CheckStatus::Checking) {
        return false;
    }
    status = m_state->checkStatus;
    release = m_state->release;
    error = m_state->checkError;
    m_state->checkResultReady = false;
    return true;
}

void AppUpdater::CheckWorker(std::shared_ptr<SharedState> state, std::wstring apiUrl) {
    UpdateRelease release;
    std::wstring error;
    const bool ok = FetchLatestRelease(apiUrl, release, error);

    std::lock_guard<std::mutex> lock(state->mutex);
    if (ok) {
        state->release = release;
        state->checkError.clear();
        state->checkStatus = IsNewerVersion(release.tagName, CurrentAppVersion())
            ? CheckStatus::UpdateAvailable
            : CheckStatus::UpToDate;
    } else {
        state->checkStatus = CheckStatus::Failed;
        state->checkError = error.empty() ? L"最新版を確認できませんでした。" : error;
    }
    state->checkResultReady = true;
}

bool AppUpdater::StartDownload() {
    UpdateRelease release;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (m_state->downloadStatus == DownloadStatus::Downloading) {
            return false;
        }
        release = m_state->release;
        if (release.exeUrl.empty() || release.sha256Url.empty()) {
            m_state->downloadStatus = DownloadStatus::Failed;
            m_state->downloadError =
                L"このリリースには更新ファイル（MultiCapView.exe / MultiCapView.exe.sha256）がありません";
            return false;
        }
        m_state->downloadStatus = DownloadStatus::Downloading;
        m_state->downloadError.clear();
        m_state->downloadReceived.store(0);
        m_state->downloadTotal.store(0);
        m_state->cancelDownload.store(false);
    }
    if (m_downloadThread.joinable()) {
        m_downloadThread.join();
    }
    m_downloadThread =
        std::thread(&AppUpdater::DownloadWorker, m_state, release, ExePath());
    return true;
}

bool AppUpdater::IsDownloading() const {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->downloadStatus == DownloadStatus::Downloading ||
           m_state->downloadStatus == DownloadStatus::Verifying;
}

void AppUpdater::CancelDownload() {
    m_state->cancelDownload.store(true);
}

AppUpdater::DownloadStatus AppUpdater::GetDownloadState(int& percent, std::wstring& error) const {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    percent = -1;
    error = m_state->downloadError;
    if (m_state->downloadStatus == DownloadStatus::Downloading) {
        const uint64_t total = m_state->downloadTotal.load();
        const uint64_t received = m_state->downloadReceived.load();
        if (total > 0) {
            percent = static_cast<int>(std::min<uint64_t>(100, received * 100 / total));
        }
    }
    return m_state->downloadStatus;
}

uint64_t AppUpdater::DownloadedBytes() const {
    return m_state->downloadReceived.load();
}

void AppUpdater::DownloadWorker(
    std::shared_ptr<SharedState> state, UpdateRelease release, std::wstring exePath) {
    auto fail = [&state](std::wstring const& message) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->downloadStatus = DownloadStatus::Failed;
        state->downloadError = message;
    };
    auto cancelled = [&state]() {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->downloadStatus = DownloadStatus::Cancelled;
        state->downloadError.clear();
    };

    if (exePath.empty()) {
        fail(L"実行ファイルの場所が分かりませんでした");
        return;
    }

    // 保存先: ふつうは exe の隣（MultiCapView.exe.new）。書き込めないときは %TEMP%。
    std::wstring newPath = exePath + L".new";
    if (!CanWriteFile(newPath)) {
        const std::wstring tempDir = TempDirectory() + L"MultiCapView-update";
        CreateDirectoryW(tempDir.c_str(), nullptr);
        newPath = tempDir + L"\\MultiCapView.exe.new";
        if (!CanWriteFile(newPath)) {
            fail(L"更新ファイルを保存できる場所が見つかりませんでした");
            return;
        }
    }
    const std::wstring shaPath = newPath + L".sha256";

    // 1) .sha256 を取る（小さいのでメモリへ）
    std::string shaText;
    {
        std::wstring error;
        if (!HttpGetToString(release.sha256Url, 64 * 1024, shaText, error)) {
            fail(error);
            return;
        }
    }

    // 2) exe をダウンロード
    {
        std::wstring error;
        if (!HttpDownloadToFile(
                release.exeUrl,
                newPath,
                state->downloadReceived,
                state->downloadTotal,
                state->cancelDownload,
                error)) {
            DeleteFileW(newPath.c_str());
            if (state->cancelDownload.load()) {
                cancelled();
            } else {
                fail(error);
            }
            return;
        }
    }

    // 3) SHA-256 を照合
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->downloadStatus = DownloadStatus::Verifying;
    }
    std::string actual;
    std::wstring error;
    if (!ComputeFileSha256(newPath, actual, error)) {
        DeleteFileW(newPath.c_str());
        fail(error);
        return;
    }
    const std::string expected = NormalizeSha256Text(shaText);
    if (expected.size() != actual.size() || !std::equal(expected.begin(), expected.end(), actual.begin())) {
        DeleteFileW(newPath.c_str());
        fail(L"ダウンロードしたファイルの SHA-256 が一致しませんでした（ダウンロードをやり直してください）");
        return;
    }

    // .sha256 も残す。適用直前に差し替え役がこれと照合し直すので、
    // 残せなければ更新へ進ませない（更新後の起動時に消す）。
    HANDLE shaFile = CreateFileW(
        shaPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD shaWritten = 0;
    const bool shaSaved = shaFile != INVALID_HANDLE_VALUE &&
                          WriteFile(
                              shaFile,
                              shaText.data(),
                              static_cast<DWORD>(shaText.size()),
                              &shaWritten,
                              nullptr) &&
                          shaWritten == static_cast<DWORD>(shaText.size());
    if (shaFile != INVALID_HANDLE_VALUE) {
        CloseHandle(shaFile);
    }
    if (!shaSaved) {
        DeleteFileW(newPath.c_str());
        DeleteFileW(shaPath.c_str());
        fail(L"検証用のファイル（MultiCapView.exe.new.sha256）を保存できませんでした");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->workerExePath = newPath;
        state->targetExePath = exePath;
        state->downloadStatus = DownloadStatus::Ready;
    }
}

bool AppUpdater::LaunchUpdateWorker(std::wstring& error) {
    std::wstring workerPath;
    std::wstring targetPath;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (m_state->downloadStatus != DownloadStatus::Ready) {
            error = L"更新ファイルの準備ができていません";
            return false;
        }
        workerPath = m_state->workerExePath;
        targetPath = m_state->targetExePath;
    }
    if (GetFileAttributesW(workerPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = L"更新ファイル（MultiCapView.exe.new）が見つかりません";
        return false;
    }

    const std::wstring commandLine = L"\"" + workerPath + L"\" --apply-update " +
                                     std::to_wstring(GetCurrentProcessId()) + L" \"" + targetPath +
                                     L"\"";
    std::vector<wchar_t> buffer(commandLine.begin(), commandLine.end());
    buffer.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = static_cast<DWORD>(sizeof(startup));
    PROCESS_INFORMATION process{};
    const std::wstring workingDirectory = DirectoryOf(targetPath);
    const BOOL started = CreateProcessW(
        workerPath.c_str(),
        buffer.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        workingDirectory.empty() ? nullptr : workingDirectory.c_str(),
        &startup,
        &process);
    if (!started) {
        error = L"更新プログラムを起動できませんでした（" + FormatWin32Error(GetLastError()) + L"）";
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

void AppUpdater::CleanupStaleUpdateFiles() {
    // --cleanup-update <path>: 更新のあとに残ったファイルを消す（更新後の起動で渡される）
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i + 1 < argc; ++i) {
            if (EqualsIgnoreCase(argv[i], L"--cleanup-update") &&
                IsAllowedCleanupPath(argv[i + 1])) {
                DeleteFileW(argv[i + 1]);
            }
        }
        LocalFree(argv);
    }

    // 失敗した更新の残り（exe の隣の .new と、その .sha256）を消す。
    const std::wstring exePath = ExePath();
    if (exePath.empty()) {
        return;
    }
    DeleteFileW((exePath + L".new").c_str());
    DeleteFileW((exePath + L".new.sha256").c_str());
    // 旧版へ戻したときに退避した新版（差し替え役が実行中だと消せないことがある）。
    // .bak は消さない（差し替え役が起動確認中かもしれないため。次回更新で上書きされる）。
    DeleteFileW((exePath + L".failed").c_str());
}

bool AppUpdater::RunUpdateCommandIfPresent(int& exitCode) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return false;
    }
    bool handled = false;
    if (argc >= 4 && EqualsIgnoreCase(argv[1], L"--apply-update")) {
        exitCode = ApplyUpdateWorker(argv[3], argv[2]);
        handled = true;
    }
    LocalFree(argv);
    return handled;
}

} // namespace mcv
