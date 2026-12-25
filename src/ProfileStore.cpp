// MultiCapView (MCV) - レイアウトの保存と読み込み（実装）
//
// 保存形式は「キー=値」の行を並べただけの UTF-8 テキストです。
//
//   version=1
//   session.valid=1
//   session.window.left=100
//   ...
//   session.source0.kind=window
//   ...
//   profile.count=2
//   profile0.name=ゲーム配信
//   profile0.source0.kind=capture
//   ...
//
// プロファイル名は値として持つので、日本語・記号・空白を含む名前でもそのまま使えます
// （値の中の改行・バックスラッシュだけをエスケープします）。
// 保存は毎回まるごと書き直すので、削除しても番号の穴は残りません。
#include "ProfileStore.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mcv {

namespace {

constexpr wchar_t kFileName[] = L"mcv_profiles.ini";
constexpr char kKindWindow[] = "window";
constexpr char kKindCaptureDevice[] = "capture";
constexpr char kKindMonitor[] = "monitor";
constexpr char kKindText[] = "text";
// 名前の長さの上限（メニューに出すだけなので、長すぎるものは切り詰めて保存する）。
constexpr size_t kMaxNameLength = 120;

// ---------------------------------------------------------------------------
// UTF-8 ↔ ワイド文字（Windows の API を使わず、この形式のためだけに変換する）
// ---------------------------------------------------------------------------

void AppendUtf8(std::string& out, unsigned int codepoint) {
    if (codepoint <= 0x7F) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
}

std::string WideToUtf8(std::wstring const& text) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        unsigned int codepoint = static_cast<unsigned int>(text[i]);
        if constexpr (sizeof(wchar_t) == 2) {
            // UTF-16（Windows）: サロゲートペアを 1 文字にまとめる
            if (codepoint >= 0xD800 && codepoint <= 0xDBFF && i + 1 < text.size()) {
                const unsigned int low = static_cast<unsigned int>(text[i + 1]);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (low - 0xDC00);
                    ++i;
                }
            }
        }
        AppendUtf8(out, codepoint);
        ++i;
    }
    return out;
}

std::wstring Utf8ToWide(std::string const& text) {
    std::wstring out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        unsigned int codepoint = 0;
        size_t extra = 0;
        if (lead < 0x80) {
            codepoint = lead;
        } else if ((lead & 0xE0) == 0xC0) {
            codepoint = lead & 0x1F;
            extra = 1;
        } else if ((lead & 0xF0) == 0xE0) {
            codepoint = lead & 0x0F;
            extra = 2;
        } else if ((lead & 0xF8) == 0xF0) {
            codepoint = lead & 0x07;
            extra = 3;
        } else {
            ++i; // 壊れたバイトは読み飛ばす
            continue;
        }
        if (i + extra >= text.size()) {
            break; // 途中で切れている
        }
        bool ok = true;
        for (size_t k = 1; k <= extra; ++k) {
            const unsigned char next = static_cast<unsigned char>(text[i + k]);
            if ((next & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            codepoint = (codepoint << 6) | (next & 0x3F);
        }
        if (!ok) {
            ++i;
            continue;
        }
        i += extra + 1;

        if constexpr (sizeof(wchar_t) == 2) {
            if (codepoint >= 0x10000 && codepoint <= 0x10FFFF) {
                codepoint -= 0x10000;
                out.push_back(static_cast<wchar_t>(0xD800 + (codepoint >> 10)));
                out.push_back(static_cast<wchar_t>(0xDC00 + (codepoint & 0x3FF)));
                continue;
            }
        }
        out.push_back(static_cast<wchar_t>(codepoint));
    }
    return out;
}

// ---------------------------------------------------------------------------
// 値のエスケープ（改行とバックスラッシュだけ）
// ---------------------------------------------------------------------------

std::string EscapeValue(std::wstring const& value) {
    const std::string utf8 = WideToUtf8(value);
    std::string out;
    out.reserve(utf8.size() + 8);
    for (char ch : utf8) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        default:
            out.push_back(ch);
            break;
        }
    }
    return out;
}

std::wstring UnescapeValue(std::string const& value) {
    std::string unescaped;
    unescaped.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '\\' || i + 1 >= value.size()) {
            unescaped.push_back(value[i]);
            continue;
        }
        ++i;
        switch (value[i]) {
        case 'n':
            unescaped.push_back('\n');
            break;
        case 'r':
            unescaped.push_back('\r');
            break;
        default:
            unescaped.push_back(value[i]);
            break;
        }
    }
    return Utf8ToWide(unescaped);
}

// ---------------------------------------------------------------------------
// 数値・真偽値の読み書き
// ---------------------------------------------------------------------------

float ToFloat(std::string const& text, float fallback) {
    if (text.empty()) {
        return fallback;
    }
    char* end = nullptr;
    const float value = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || !std::isfinite(value)) {
        return fallback;
    }
    return value;
}

int ToInt(std::string const& text, int fallback) {
    if (text.empty()) {
        return fallback;
    }
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str()) {
        return fallback;
    }
    return static_cast<int>(value);
}

bool ToBool(std::string const& text, bool fallback) {
    if (text.empty()) {
        return fallback;
    }
    return text == "1" || text == "true" || text == "yes";
}

std::string FloatText(float value) {
    char buffer[48]{};
    std::snprintf(buffer, sizeof(buffer), "%.6g", static_cast<double>(value));
    return std::string(buffer);
}

// ---------------------------------------------------------------------------
// 読み込んだ行（キー → 値）
// ---------------------------------------------------------------------------

class KeyValueMap {
public:
    void Add(std::string key, std::string value) {
        m_items.emplace_back(std::move(key), std::move(value));
    }

    bool Has(std::string const& key) const {
        for (auto const& item : m_items) {
            if (item.first == key) {
                return true;
            }
        }
        return false;
    }

    std::string Get(std::string const& key, std::string const& fallback = std::string()) const {
        for (auto const& item : m_items) {
            if (item.first == key) {
                return item.second;
            }
        }
        return fallback;
    }

    std::wstring GetWide(std::string const& key) const { return UnescapeValue(Get(key)); }
    float GetFloat(std::string const& key, float fallback) const { return ToFloat(Get(key), fallback); }
    int GetInt(std::string const& key, int fallback) const { return ToInt(Get(key), fallback); }
    bool GetBool(std::string const& key, bool fallback) const { return ToBool(Get(key), fallback); }

private:
    std::vector<std::pair<std::string, std::string>> m_items;
};

// ---------------------------------------------------------------------------
// 書き出し
// ---------------------------------------------------------------------------

class Writer {
public:
    explicit Writer(std::string& out) noexcept : m_out(out) {}

    void Raw(std::string const& key, std::string const& value) {
        m_out += key;
        m_out += '=';
        m_out += value;
        m_out += '\n';
    }
    void Wide(std::string const& key, std::wstring const& value) { Raw(key, EscapeValue(value)); }
    void Float(std::string const& key, float value) { Raw(key, FloatText(value)); }
    void Int(std::string const& key, int value) { Raw(key, std::to_string(value)); }
    void Long(std::string const& key, long value) { Raw(key, std::to_string(value)); }
    void Bool(std::string const& key, bool value) { Raw(key, value ? "1" : "0"); }

private:
    std::string& m_out;
};

char const* KindToText(SavedKind kind) {
    switch (kind) {
    case SavedKind::CaptureDevice:
        return kKindCaptureDevice;
    case SavedKind::Monitor:
        return kKindMonitor;
    case SavedKind::Text:
        return kKindText;
    case SavedKind::Window:
    default:
        return kKindWindow;
    }
}

SavedKind KindFromText(std::string const& text) {
    if (text == kKindCaptureDevice) {
        return SavedKind::CaptureDevice;
    }
    if (text == kKindMonitor) {
        return SavedKind::Monitor;
    }
    if (text == kKindText) {
        return SavedKind::Text;
    }
    return SavedKind::Window;
}

void WriteText(Writer& writer, std::string const& prefix, SavedText const& text) {
    writer.Wide(prefix + ".text", text.text);
    writer.Wide(prefix + ".font", text.fontFamily);
    writer.Float(prefix + ".size", text.fontSize);
    writer.Bool(prefix + ".bold", text.bold);
    writer.Bool(prefix + ".italic", text.italic);
    writer.Int(prefix + ".align", text.alignment);
    for (int i = 0; i < 4; ++i) {
        const std::string key = prefix + ".color" + std::to_string(i);
        writer.Float(key, text.textColor[i]);
    }
    writer.Float(prefix + ".outline.width", text.outlineWidth);
    for (int i = 0; i < 4; ++i) {
        const std::string key = prefix + ".outline.color" + std::to_string(i);
        writer.Float(key, text.outlineColor[i]);
    }
    for (int i = 0; i < 4; ++i) {
        const std::string key = prefix + ".background" + std::to_string(i);
        writer.Float(key, text.backgroundColor[i]);
    }
}

SavedText ReadText(KeyValueMap const& map, std::string const& prefix, SavedText fallback) {
    SavedText text = fallback;
    text.text = map.GetWide(prefix + ".text");
    const std::wstring font = map.GetWide(prefix + ".font");
    if (!font.empty()) {
        text.fontFamily = font;
    }
    text.fontSize = map.GetFloat(prefix + ".size", text.fontSize);
    text.bold = map.GetBool(prefix + ".bold", text.bold);
    text.italic = map.GetBool(prefix + ".italic", text.italic);
    text.alignment = map.GetInt(prefix + ".align", text.alignment);
    for (int i = 0; i < 4; ++i) {
        const std::string key = prefix + ".color" + std::to_string(i);
        text.textColor[i] = map.GetFloat(key, text.textColor[i]);
    }
    text.outlineWidth = map.GetFloat(prefix + ".outline.width", text.outlineWidth);
    for (int i = 0; i < 4; ++i) {
        const std::string key = prefix + ".outline.color" + std::to_string(i);
        text.outlineColor[i] = map.GetFloat(key, text.outlineColor[i]);
    }
    for (int i = 0; i < 4; ++i) {
        const std::string key = prefix + ".background" + std::to_string(i);
        text.backgroundColor[i] = map.GetFloat(key, text.backgroundColor[i]);
    }
    return text;
}

void WriteSource(Writer& writer, std::string const& prefix, SavedSource const& source) {
    writer.Raw(prefix + ".kind", KindToText(source.kind));

    writer.Float(prefix + ".x", source.x);
    writer.Float(prefix + ".y", source.y);
    writer.Float(prefix + ".w", source.w);
    writer.Float(prefix + ".h", source.h);
    writer.Float(prefix + ".crop.left", source.cropLeft);
    writer.Float(prefix + ".crop.top", source.cropTop);
    writer.Float(prefix + ".crop.right", source.cropRight);
    writer.Float(prefix + ".crop.bottom", source.cropBottom);

    writer.Bool(prefix + ".canvasfit", source.canvasFit);
    if (source.canvasFit) {
        writer.Float(prefix + ".restore.x", source.restoreX);
        writer.Float(prefix + ".restore.y", source.restoreY);
        writer.Float(prefix + ".restore.w", source.restoreW);
        writer.Float(prefix + ".restore.h", source.restoreH);
    }

    writer.Bool(prefix + ".audio.enabled", source.audioEnabled);
    writer.Float(prefix + ".audio.volume", source.audioVolume);
    if (!source.audioDeviceId.empty()) {
        writer.Wide(prefix + ".audio.device", source.audioDeviceId);
        writer.Wide(prefix + ".audio.deviceName", source.audioDeviceName);
    }

    switch (source.kind) {
    case SavedKind::Window:
        writer.Wide(prefix + ".window.exe", source.windowExe);
        writer.Wide(prefix + ".window.title", source.windowTitle);
        writer.Bool(prefix + ".cursor", source.cursorVisible);
        break;
    case SavedKind::CaptureDevice:
        writer.Wide(prefix + ".device.path", source.devicePath);
        writer.Wide(prefix + ".device.name", source.deviceName);
        break;
    case SavedKind::Monitor:
        writer.Wide(prefix + ".monitor.device", source.monitorDevice);
        writer.Int(prefix + ".monitor.index", source.monitorIndex);
        writer.Bool(prefix + ".cursor", source.cursorVisible);
        break;
    case SavedKind::Text:
        WriteText(writer, prefix + ".text", source.text);
        break;
    }
}

SavedSource ReadSource(KeyValueMap const& map, std::string const& prefix) {
    SavedSource source;
    source.kind = KindFromText(map.Get(prefix + ".kind"));

    source.x = map.GetFloat(prefix + ".x", source.x);
    source.y = map.GetFloat(prefix + ".y", source.y);
    source.w = map.GetFloat(prefix + ".w", source.w);
    source.h = map.GetFloat(prefix + ".h", source.h);
    source.cropLeft = map.GetFloat(prefix + ".crop.left", source.cropLeft);
    source.cropTop = map.GetFloat(prefix + ".crop.top", source.cropTop);
    source.cropRight = map.GetFloat(prefix + ".crop.right", source.cropRight);
    source.cropBottom = map.GetFloat(prefix + ".crop.bottom", source.cropBottom);

    source.canvasFit = map.GetBool(prefix + ".canvasfit", source.canvasFit);
    source.restoreX = map.GetFloat(prefix + ".restore.x", source.x);
    source.restoreY = map.GetFloat(prefix + ".restore.y", source.y);
    source.restoreW = map.GetFloat(prefix + ".restore.w", source.w);
    source.restoreH = map.GetFloat(prefix + ".restore.h", source.h);

    source.audioEnabled = map.GetBool(prefix + ".audio.enabled", source.audioEnabled);
    source.audioVolume = map.GetFloat(prefix + ".audio.volume", source.audioVolume);
    source.audioDeviceId = map.GetWide(prefix + ".audio.device");
    source.audioDeviceName = map.GetWide(prefix + ".audio.deviceName");

    switch (source.kind) {
    case SavedKind::Window:
        source.windowExe = map.GetWide(prefix + ".window.exe");
        source.windowTitle = map.GetWide(prefix + ".window.title");
        source.cursorVisible = map.GetBool(prefix + ".cursor", false);
        break;
    case SavedKind::CaptureDevice:
        source.devicePath = map.GetWide(prefix + ".device.path");
        source.deviceName = map.GetWide(prefix + ".device.name");
        break;
    case SavedKind::Monitor:
        source.monitorDevice = map.GetWide(prefix + ".monitor.device");
        source.monitorIndex = map.GetInt(prefix + ".monitor.index", -1);
        source.cursorVisible = map.GetBool(prefix + ".cursor", false);
        break;
    case SavedKind::Text:
        source.text = ReadText(map, prefix + ".text", source.text);
        break;
    }
    return source;
}

void WriteLayout(Writer& writer, std::string const& prefix, SavedLayout const& layout) {
    writer.Bool(prefix + ".valid", true);
    writer.Long(prefix + ".window.left", layout.windowLeft);
    writer.Long(prefix + ".window.top", layout.windowTop);
    writer.Long(prefix + ".window.right", layout.windowRight);
    writer.Long(prefix + ".window.bottom", layout.windowBottom);
    writer.Bool(prefix + ".maximized", layout.maximized);
    writer.Bool(prefix + ".menubar", layout.menuBarVisible);
    writer.Int(prefix + ".scalemode", layout.scaleMode);

    writer.Int(prefix + ".source.count", static_cast<int>(layout.sources.size()));
    for (size_t i = 0; i < layout.sources.size(); ++i) {
        WriteSource(writer, prefix + ".source" + std::to_string(i), layout.sources[i]);
    }
}

bool ReadLayout(KeyValueMap const& map, std::string const& prefix, SavedLayout& out) {
    if (!map.GetBool(prefix + ".valid", false)) {
        return false;
    }
    SavedLayout layout;
    layout.valid = true;
    layout.windowLeft = static_cast<long>(map.GetInt(prefix + ".window.left", 0));
    layout.windowTop = static_cast<long>(map.GetInt(prefix + ".window.top", 0));
    layout.windowRight = static_cast<long>(map.GetInt(prefix + ".window.right", 0));
    layout.windowBottom = static_cast<long>(map.GetInt(prefix + ".window.bottom", 0));
    layout.maximized = map.GetBool(prefix + ".maximized", false);
    layout.menuBarVisible = map.GetBool(prefix + ".menubar", true);
    layout.scaleMode = map.GetInt(prefix + ".scalemode", 1);

    const int count = (std::max)(0, (std::min)(map.GetInt(prefix + ".source.count", 0), 64));
    layout.sources.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        layout.sources.push_back(ReadSource(map, prefix + ".source" + std::to_string(i)));
    }
    out = std::move(layout);
    return true;
}

// 名前の前後の空白を落とし、長すぎるものは切り詰める。
std::wstring NormalizeName(std::wstring const& name) {
    size_t begin = 0;
    size_t end = name.size();
    auto isSpace = [](wchar_t ch) {
        return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\u3000';
    };
    while (begin < end && isSpace(name[begin])) {
        ++begin;
    }
    while (end > begin && isSpace(name[end - 1])) {
        --end;
    }
    std::wstring trimmed = name.substr(begin, end - begin);
    if (trimmed.size() > kMaxNameLength) {
        trimmed.resize(kMaxNameLength);
    }
    return trimmed;
}

// 読み込めなかった元のファイルを .bak へ複写して残す（上書き保存の前に呼ぶ）。
// 既に .bak がある場合は .bak.1、.bak.2 … と空いている名前を使う。
// 複写できたら true で、退避先を backupPath に入れる。
bool BackupUnreadableFile(std::filesystem::path const& target, std::wstring& backupPath) {
    for (int i = 0; i < 100; ++i) {
        std::filesystem::path candidate = target;
        candidate += (i == 0) ? std::filesystem::path(L".bak")
                              : std::filesystem::path(L".bak." + std::to_wstring(i));
        std::error_code error;
        if (std::filesystem::exists(candidate, error)) {
            continue;
        }
        if (error) {
            return false;
        }
        if (std::filesystem::copy_file(target, candidate, error) && !error) {
            backupPath = candidate.wstring();
            return true;
        }
        return false;
    }
    return false;
}

} // namespace

std::wstring ProfileStore::DefaultPath() {
#ifdef _WIN32
    wchar_t modulePath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return std::wstring();
    }
    std::wstring path(modulePath, length);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return std::wstring(kFileName);
    }
    return path.substr(0, slash + 1) + kFileName;
#else
    return std::wstring(kFileName);
#endif
}

bool ProfileStore::Load(std::wstring const& path) {
    m_path = path;
    m_lastSession = SavedLayout{};
    m_names.clear();
    m_layouts.clear();
    m_lastError.clear();
    m_loadFailed = false;
    m_backupPath.clear();

    if (path.empty()) {
        return true; // 保存先が分からない（設定は読まない）
    }

    const std::filesystem::path filePath(path);
    std::error_code error;
    const bool fileExists = std::filesystem::exists(filePath, error);
    if (error) {
        // 有るかどうかすら分からないまま空で上書きしないよう、失敗として扱う。
        m_loadFailed = true;
        m_lastError = L"プロファイルのファイルを確認できませんでした。";
        return false;
    }
    if (!fileExists) {
        return true; // まだ一度も保存していない
    }

    std::ifstream input(filePath, std::ios::binary);
    if (!input) {
        m_loadFailed = true;
        m_lastError = L"プロファイルのファイルを開けませんでした。";
        return false;
    }
    const std::string text(
        (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (input.bad()) {
        m_loadFailed = true;
        m_lastError = L"プロファイルのファイルを読み込めませんでした。";
        return false;
    }

    KeyValueMap map;
    size_t position = 0;
    bool firstLine = true;
    while (position <= text.size()) {
        const size_t lineEnd = text.find('\n', position);
        const size_t length =
            (lineEnd == std::string::npos) ? (text.size() - position) : (lineEnd - position);
        std::string line = text.substr(position, length);
        position = (lineEnd == std::string::npos) ? text.size() + 1 : lineEnd + 1;

        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (firstLine) {
            firstLine = false;
            // BOM 付きで保存された場合に備えて読み飛ばす
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        if (line.empty() || line[0] == '#' || line[0] == ';') {
            continue;
        }
        const size_t equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        std::string key = line.substr(0, equals);
        while (!key.empty() && (key.front() == ' ' || key.front() == '\t')) {
            key.erase(key.begin());
        }
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) {
            key.pop_back();
        }
        if (key.empty()) {
            continue;
        }
        map.Add(std::move(key), line.substr(equals + 1));
    }

    // 保存したファイルには必ず version / profile.count / session.valid の
    // どれかが入っている。どれも無い（空ファイルを含む）場合は、
    // 壊れているとみなして空の状態で上書きしないようにする。
    if (!map.Has("version") && !map.Has("profile.count") && !map.Has("session.valid")) {
        m_loadFailed = true;
        m_lastError = L"プロファイルの内容を読み取れませんでした（壊れている可能性があります）。";
        return false;
    }

    SavedLayout session;
    if (ReadLayout(map, "session", session)) {
        m_lastSession = std::move(session);
    }

    const int count = (std::max)(0, (std::min)(map.GetInt("profile.count", 0), 64));
    for (int i = 0; i < count; ++i) {
        const std::string prefix = "profile" + std::to_string(i);
        const std::wstring name = NormalizeName(map.GetWide(prefix + ".name"));
        SavedLayout layout;
        if (name.empty() || !ReadLayout(map, prefix, layout)) {
            continue;
        }
        if (HasProfile(name)) {
            continue; // 同じ名前が二重にあったら先に読んだほうを使う
        }
        m_names.push_back(name);
        m_layouts.push_back(std::move(layout));
    }
    if (count > 0 && m_names.empty()) {
        // プロファイルがあるはずなのに 1 件も読めなかった場合も、
        // 空で上書きして消してしまわないよう失敗として扱う。
        m_lastSession = SavedLayout{};
        m_loadFailed = true;
        m_lastError = L"保存されていたプロファイルを読み取れませんでした（壊れている可能性があります）。";
        return false;
    }
    return true;
}

bool ProfileStore::Save(std::wstring const& path) const {
    m_lastError.clear();
    if (path.empty()) {
        m_lastError = L"保存先のフォルダーが分かりませんでした。";
        return false;
    }

    if (m_loadFailed && path == m_path) {
        // 読み込めなかった元のファイルを、空の状態で上書きして消さない。
        // 先に .bak へ退避し、退避できない場合は保存自体をやめる。
        const std::filesystem::path target(path);
        std::error_code error;
        const bool fileExists = std::filesystem::exists(target, error);
        if (error) {
            m_lastError = L"読み込めなかったプロファイルを確認できなかったため、上書き保存をやめました。";
            return false;
        }
        if (fileExists) {
            std::wstring backupPath;
            if (!BackupUnreadableFile(target, backupPath)) {
                m_lastError =
                    L"読み込めなかったプロファイルを退避（.bak への複写）できなかったため、上書き保存をやめました。";
                return false;
            }
            m_backupPath = backupPath;
        }
        m_loadFailed = false;
    }

    std::string out;
    out += "# MultiCapView (MCV) のレイアウトとプロファイル（UTF-8）\n";
    out += "# 終了時のレイアウトと、メニューの「プロファイル」で保存した名前付きのレイアウトです。\n";
    out += "# MCV が自動で書き換えるので、編集するときは MCV を終了してからにしてください。\n";
    out += "version=1\n";

    Writer writer(out);
    if (m_lastSession.valid) {
        WriteLayout(writer, "session", m_lastSession);
    }

    writer.Int("profile.count", static_cast<int>(m_layouts.size()));
    for (size_t i = 0; i < m_layouts.size(); ++i) {
        const std::string prefix = "profile" + std::to_string(i);
        writer.Wide(prefix + ".name", m_names[i]);
        WriteLayout(writer, prefix, m_layouts[i]);
    }

    // 一時ファイルに書いてから置き換える（書き込み中に落ちても、前のファイルを壊さない）。
    const std::filesystem::path target(path);
    std::filesystem::path temporary = target;
    temporary += std::filesystem::path(L".tmp");

    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            m_lastError = L"プロファイルのファイルを作れませんでした。";
            return false;
        }
        output.write(out.data(), static_cast<std::streamsize>(out.size()));
        output.flush();
        if (!output) {
            m_lastError = L"プロファイルを書き込めませんでした。";
            output.close();
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            return false;
        }
    }

    std::error_code error;
    std::filesystem::rename(temporary, target, error);
    if (error) {
        // 置き換えに対応していない環境向け（いったん消してから動かす）
        std::error_code ignored;
        std::filesystem::remove(target, ignored);
        error.clear();
        std::filesystem::rename(temporary, target, error);
        if (error) {
            m_lastError = L"プロファイルを保存できませんでした（書き込み権限を確認してください）。";
            std::filesystem::remove(temporary, ignored);
            return false;
        }
    }
    return true;
}

bool ProfileStore::LoadDefault() {
    return Load(DefaultPath());
}

bool ProfileStore::SaveDefault() const {
    return Save(m_path.empty() ? DefaultPath() : m_path);
}

void ProfileStore::SetLastSession(SavedLayout layout) {
    layout.valid = true;
    m_lastSession = std::move(layout);
}

bool ProfileStore::HasProfile(std::wstring const& name) const {
    const std::wstring normalized = NormalizeName(name);
    for (std::wstring const& existing : m_names) {
        if (existing == normalized) {
            return true;
        }
    }
    return false;
}

bool ProfileStore::GetProfile(std::wstring const& name, SavedLayout& out) const {
    const std::wstring normalized = NormalizeName(name);
    for (size_t i = 0; i < m_names.size(); ++i) {
        if (m_names[i] == normalized) {
            out = m_layouts[i];
            out.valid = true;
            return true;
        }
    }
    return false;
}

bool ProfileStore::SetProfile(std::wstring const& name, SavedLayout layout) {
    const std::wstring normalized = NormalizeName(name);
    if (normalized.empty()) {
        m_lastError = L"プロファイル名を入力してください。";
        return false;
    }
    layout.valid = true;
    for (size_t i = 0; i < m_names.size(); ++i) {
        if (m_names[i] == normalized) {
            m_layouts[i] = std::move(layout);
            return true;
        }
    }
    m_names.push_back(normalized);
    m_layouts.push_back(std::move(layout));
    return true;
}

bool ProfileStore::DeleteProfile(std::wstring const& name) {
    const std::wstring normalized = NormalizeName(name);
    for (size_t i = 0; i < m_names.size(); ++i) {
        if (m_names[i] == normalized) {
            m_names.erase(m_names.begin() + static_cast<std::ptrdiff_t>(i));
            m_layouts.erase(m_layouts.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

} // namespace mcv
