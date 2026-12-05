// MultiCapView (MCV) - 接続しているモニター（画面全体）の列挙
#include "MonitorList.h"

namespace mcv {

namespace {

// モニターの型番を取る。
//   \\.\DISPLAY1 のような「モニターのデバイス名」をそのまま EnumDisplayDevicesW に渡すと
//   アダプターの情報が返るため、いったんアダプターを列挙して名前が一致するものを探し、
//   そのアダプターの 0 番（実際のモニター）を読む。取れない環境では空を返す。
std::wstring QueryMonitorModelName(std::wstring const& deviceName) {
    if (deviceName.empty()) {
        return {};
    }

    for (DWORD adapterIndex = 0;; ++adapterIndex) {
        DISPLAY_DEVICEW adapter{};
        adapter.cb = sizeof(adapter);
        if (!EnumDisplayDevicesW(nullptr, adapterIndex, &adapter, 0)) {
            break;
        }
        if (deviceName != adapter.DeviceName) {
            continue;
        }

        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        if (EnumDisplayDevicesW(adapter.DeviceName, 0, &monitor, 0)) {
            const std::wstring name = monitor.DeviceString;
            // 「Generic PnP Monitor」は型番が取れなかったときの既定名なので出さない。
            if (!name.empty() && name != L"Generic PnP Monitor") {
                return name;
            }
        }
        return {};
    }
    return {};
}

struct MonitorEnumContext {
    std::vector<MonitorEntry> monitors;
};

BOOL CALLBACK MonitorEnumProc(HMONITOR monitor, HDC /*hdc*/, LPRECT /*rect*/, LPARAM param) {
    auto* context = reinterpret_cast<MonitorEnumContext*>(param);
    if (context == nullptr) {
        return TRUE;
    }

    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return TRUE;
    }

    MonitorEntry entry;
    entry.monitor = monitor;
    entry.bounds = info.rcMonitor;
    entry.width = info.rcMonitor.right - info.rcMonitor.left;
    entry.height = info.rcMonitor.bottom - info.rcMonitor.top;
    entry.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
    entry.deviceName = info.szDevice;
    entry.displayName = QueryMonitorModelName(entry.deviceName);

    // 「ディスプレイ 1 (1920x1080) [主]」の形（EnumDisplayMonitors の順に 1 から数える）。
    const std::wstring number = std::to_wstring(context->monitors.size() + 1);
    entry.label = L"ディスプレイ ";
    entry.label += number;
    entry.label += L" (";
    entry.label += std::to_wstring(entry.width);
    entry.label += L"x";
    entry.label += std::to_wstring(entry.height);
    entry.label += L")";
    if (entry.primary) {
        entry.label += L" [主]";
    }
    if (!entry.displayName.empty()) {
        entry.label += L"  ";
        entry.label += entry.displayName;
    }

    context->monitors.push_back(std::move(entry));
    return TRUE;
}

} // namespace

std::vector<MonitorEntry> EnumerateMonitors() {
    MonitorEnumContext context;
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, reinterpret_cast<LPARAM>(&context));
    return std::move(context.monitors);
}

} // namespace mcv
