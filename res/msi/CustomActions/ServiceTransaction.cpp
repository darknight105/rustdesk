#include "pch.h"
#include "ServicePlan.h"
#include <fstream>
#include <memory>
#include <type_traits>
#include <vector>
#include <strutil.h>

namespace {
using Handle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, decltype(&CloseServiceHandle)>;
constexpr DWORD TimeoutMs = 30000;

struct WcaString {
    LPWSTR value = nullptr;
    ~WcaString() { ReleaseStr(value); }
};

DWORD Stop(SC_HANDLE service) {
    const auto start = GetTickCount64();
    for (;;) {
        SERVICE_STATUS status{};
        if (!QueryServiceStatus(service, &status)) return GetLastError();
        if (status.dwCurrentState == SERVICE_STOPPED) return ERROR_SUCCESS;
        if (status.dwCurrentState != SERVICE_STOP_PENDING &&
            !ControlService(service, SERVICE_CONTROL_STOP, &status)) {
            DWORD error = GetLastError();
            if (error == ERROR_SERVICE_NOT_ACTIVE) return ERROR_SUCCESS;
            if (error != ERROR_SERVICE_CANNOT_ACCEPT_CTRL) return error;
        }
        if (GetTickCount64() - start >= TimeoutMs) return ERROR_TIMEOUT;
        Sleep(100);
    }
}

DWORD Start(SC_HANDLE service, bool verify) {
    if (!StartServiceW(service, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
        return GetLastError();
    if (!verify) return ERROR_SUCCESS;
    const auto start = GetTickCount64();
    for (;;) {
        SERVICE_STATUS status{};
        if (!QueryServiceStatus(service, &status)) return GetLastError();
        if (status.dwCurrentState == SERVICE_RUNNING) return ERROR_SUCCESS;
        if (status.dwCurrentState == SERVICE_STOPPED)
            return status.dwWin32ExitCode ? status.dwWin32ExitCode : ERROR_SERVICE_NOT_ACTIVE;
        if (GetTickCount64() - start >= TimeoutMs) return ERROR_TIMEOUT;
        Sleep(100);
    }
}

DWORD Quiesce(LPWSTR data) {
    auto operation = wcschr(data, L'|');
    if (!operation) return ERROR_INVALID_DATA;
    *operation++ = 0;
    const bool remove = DeleteForRemoval(operation);
    Handle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle);
    if (!manager) return GetLastError();
    Handle service(OpenServiceW(manager.get(), data, SERVICE_STOP | SERVICE_QUERY_STATUS |
        (remove ? DELETE : 0)), CloseServiceHandle);
    if (!service) {
        auto e = GetLastError();
        return e == ERROR_SERVICE_DOES_NOT_EXIST || e == ERROR_SERVICE_MARKED_FOR_DELETE ? ERROR_SUCCESS : e;
    }
    DWORD e = Stop(service.get());
    if (e == ERROR_SUCCESS && remove && !DeleteService(service.get())) e = GetLastError();
    return e == ERROR_SERVICE_MARKED_FOR_DELETE ? ERROR_SUCCESS : e;
}

DWORD ReadServiceConfig(SC_HANDLE service, std::vector<BYTE>& buffer) {
    DWORD bytes = 0;
    QueryServiceConfigW(service, nullptr, 0, &bytes);
    DWORD error = GetLastError();
    if (error != ERROR_INSUFFICIENT_BUFFER) return error;
    buffer.resize(bytes);
    return QueryServiceConfigW(service, reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data()), bytes, &bytes)
        ? ERROR_SUCCESS : GetLastError();
}

PriorState State(DWORD state) {
    if (state == SERVICE_RUNNING || state == SERVICE_START_PENDING) return PriorState::Running;
    if (state == SERVICE_STOPPED || state == SERVICE_STOP_PENDING) return PriorState::Stopped;
    return PriorState::Unknown;
}

HRESULT Capture(MSIHANDLE install) {
    WcaString name, data;
    HRESULT hr = WcaGetProperty(L"ProductName", &name.value);
    if (FAILED(hr)) return hr;
    bool existing = MsiEvaluateConditionW(install, L"Installed OR WIX_UPGRADE_DETECTED OR "
        L"APP_WINDOWS_INSTALLER=\"#0\" OR APP_WINDOWS_INSTALLER32=\"#0\"") == MSICONDITION_TRUE;
    LPCWSTR policy = L"";
    if (MsiEvaluateConditionW(install, L"CC_CONNECTION_TYPE=\"outgoing\"") == MSICONDITION_TRUE)
        policy = L"outgoing";
    else if (MsiEvaluateConditionW(install, L"STOP_SERVICE~=\"Y\" OR STOP_SERVICE~=\"'Y'\"") == MSICONDITION_TRUE)
        policy = L"stop";
    hr = WcaSetProperty(L"ServiceStartPolicy", policy);
    if (FAILED(hr)) return hr;

    Handle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle);
    if (!manager) return HRESULT_FROM_WIN32(GetLastError());
    Handle service(OpenServiceW(manager.get(), name.value, SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG), CloseServiceHandle);
    if (!service) {
        DWORD e = GetLastError();
        if (e != ERROR_SERVICE_DOES_NOT_EXIST && e != ERROR_SERVICE_MARKED_FOR_DELETE)
            return HRESULT_FROM_WIN32(e);
        if (e == ERROR_SERVICE_MARKED_FOR_DELETE)
            WcaLog(LOGMSG_STANDARD, "Service was already marked for deletion before setup; final reconciliation will retry.");
        hr = WcaSetProperty(L"PriorServiceState", L"missing");
        if (FAILED(hr)) return hr;
        return WcaSetProperty(L"UndoServiceRemove", existing ? L"" : L"ALL");
    }
    SERVICE_STATUS status{};
    if (!QueryServiceStatus(service.get(), &status)) {
        auto error = GetLastError();
        WcaLog(LOGMSG_STANDARD, "Prior service state unknown; cannot safely queue rollback (%lu).", error);
        return HRESULT_FROM_WIN32(error);
    }
    const auto prior = State(status.dwCurrentState);
    if (prior == PriorState::Unknown) return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
    const bool running = prior == PriorState::Running;
    std::vector<BYTE> buffer;
    DWORD error = ReadServiceConfig(service.get(), buffer);
    if (error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);
    auto cfg = reinterpret_cast<const QUERY_SERVICE_CONFIGW*>(buffer.data());
    auto account = cfg->lpServiceStartName;
    // A standalone uninstall or an old nested MSI can destroy the registration.
    // SCM cannot supply a custom account's password for rollback.
    if (cfg->dwServiceType != SERVICE_WIN32_OWN_PROCESS || !account ||
        (_wcsicmp(account, L"LocalSystem") && _wcsicmp(account, L"NT AUTHORITY\\LocalService") &&
         _wcsicmp(account, L"NT AUTHORITY\\NetworkService"))) {
        WcaLog(LOGMSG_STANDARD, "Cannot restore this service type or account; service was not modified.");
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    }
    for (auto value : {name.value, cfg->lpBinaryPathName, cfg->lpDisplayName,
                       account, cfg->lpLoadOrderGroup}) {
        LPCWSTR field = value ? value : L"";
        if (wcschr(field, 128)) return E_INVALIDARG;
        hr = WcaWriteStringToCaData(field, &data.value);
        if (FAILED(hr)) return hr;
    }
    for (int value : {int(cfg->dwStartType), int(cfg->dwErrorControl), int(running)}) {
        hr = WcaWriteIntegerToCaData(value, &data.value);
        if (FAILED(hr)) return hr;
    }
    for (auto dep = cfg->lpDependencies; dep && *dep; dep += wcslen(dep) + 1) {
        if (wcschr(dep, 128)) return E_INVALIDARG;
        hr = WcaWriteStringToCaData(dep, &data.value);
        if (FAILED(hr)) return hr;
    }
    hr = WcaSetProperty(L"RestoreService", data.value);
    if (FAILED(hr)) return hr;
    return WcaSetProperty(L"PriorServiceState", running ? L"running" : L"stopped");
}

struct Registration {
    LPCWSTR name, image, display;
    DWORD startType = SERVICE_AUTO_START, errorControl = SERVICE_ERROR_NORMAL;
    LPCWSTR account = nullptr, group = nullptr, dependencies = nullptr;
};

DWORD Apply(SC_HANDLE manager, const Registration& spec, ServiceGoal goal, bool restore) {
    const DWORD access = SERVICE_START | SERVICE_STOP | SERVICE_CHANGE_CONFIG |
                         SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS;
    const bool running = goal == ServiceGoal::Start || goal == ServiceGoal::StartAndVerify;
    Handle service(OpenServiceW(manager, spec.name, access), CloseServiceHandle);
    if (service) {
        std::vector<BYTE> buffer;
        DWORD error = ReadServiceConfig(service.get(), buffer);
        if (error != ERROR_SUCCESS) return error;
        auto cfg = reinterpret_cast<const QUERY_SERVICE_CONFIGW*>(buffer.data());
        if (!running || _wcsicmp(spec.image, cfg->lpBinaryPathName)) {
            error = Stop(service.get());
            if (error != ERROR_SUCCESS) return error;
        }
        // Preserve the service object, including its DACL, account and recovery policy.
        DWORD startType = spec.startType;
        if (!restore) {
            if (running && cfg->dwStartType != SERVICE_DISABLED) startType = SERVICE_NO_CHANGE;
            if (!running && cfg->dwStartType == SERVICE_DISABLED) startType = SERVICE_NO_CHANGE;
        }
        if (!ChangeServiceConfigW(service.get(), SERVICE_NO_CHANGE, startType,
                restore ? spec.errorControl : SERVICE_NO_CHANGE, spec.image,
                restore ? spec.group : nullptr, nullptr, restore ? spec.dependencies : nullptr,
                restore && _wcsicmp(cfg->lpServiceStartName, spec.account) ? spec.account : nullptr,
                nullptr, restore ? spec.display : nullptr)) return GetLastError();
    } else {
        DWORD error = GetLastError();
        if (error != ERROR_SERVICE_DOES_NOT_EXIST) return error;
        if (goal == ServiceGoal::LeaveMissing) return ERROR_SUCCESS;
        service.reset(CreateServiceW(manager, spec.name, spec.display, access, SERVICE_WIN32_OWN_PROCESS,
            spec.startType, spec.errorControl, spec.image, spec.group, nullptr, spec.dependencies,
            spec.account, nullptr));
        if (!service) return GetLastError();
    }
    return running ? Start(service.get(), goal == ServiceGoal::StartAndVerify) : ERROR_SUCCESS;
}

DWORD Ensure(const Registration& spec, ServiceGoal goal, bool restore) {
    Handle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE), CloseServiceHandle);
    if (!manager) return GetLastError();
    const auto start = GetTickCount64();
    for (;;) {
        // Apply releases its handle before we wait. OpenService can succeed on
        // a marked object and ChangeServiceConfig can then report error 1072.
        DWORD e = Apply(manager.get(), spec, goal, restore);
        if (e == ERROR_SUCCESS && goal != ServiceGoal::LeaveMissing) {
            // Reopen by name after releasing Apply's handle. A handle can outlive
            // the registration that an older nested uninstall marked for deletion.
            Handle check(OpenServiceW(manager.get(), spec.name, SERVICE_QUERY_CONFIG), CloseServiceHandle);
            if (!check) {
                e = GetLastError();
            } else {
                std::vector<BYTE> buffer;
                e = ReadServiceConfig(check.get(), buffer);
                if (!e && _wcsicmp(reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data())->lpBinaryPathName, spec.image))
                    return ERROR_INVALID_DATA;
            }
        }
        if (e != ERROR_SERVICE_MARKED_FOR_DELETE && e != ERROR_SERVICE_EXISTS &&
            e != ERROR_SERVICE_DOES_NOT_EXIST) return e;
        if (GetTickCount64() - start >= TimeoutMs) {
            WcaLog(LOGMSG_STANDARD, "SCM registration still unavailable after 30s (last error %lu); "
                "a pending deletion may be held open. Service reconciliation failed.", e);
            return ERROR_TIMEOUT;
        }
        Sleep(100);
    }
}

HRESULT Restore(LPWSTR data) {
    WcaString name, image, display, account, group;
    for (auto field : {&name, &image, &display, &account, &group}) {
        HRESULT hr = WcaReadStringFromCaData(&data, &field->value);
        if (FAILED(hr)) return hr;
    }
    int startType, errorControl, running;
    for (auto field : {&startType, &errorControl, &running}) {
        HRESULT hr = WcaReadIntegerFromCaData(&data, field);
        if (FAILED(hr)) return hr;
    }
    std::wstring dependencies;
    while (data && *data) {
        WcaString dep;
        HRESULT hr = WcaReadStringFromCaData(&data, &dep.value);
        if (FAILED(hr)) return hr;
        dependencies.append(dep.value).push_back(L'\0');
    }
    dependencies.push_back(L'\0');
    Registration spec{name.value, image.value, display.value, DWORD(startType), DWORD(errorControl),
        account.value, group.value, dependencies.c_str()};
    return HRESULT_FROM_WIN32(Ensure(spec, running ? ServiceGoal::StartAndVerify : ServiceGoal::KeepStopped, true));
}

DWORD ReadPreference(LPCWSTR name, StopPreference& preference) {
    wchar_t windows[MAX_PATH];
    UINT length = GetSystemWindowsDirectoryW(windows, MAX_PATH);
    if (length == 0) return GetLastError();
    if (length >= MAX_PATH) return ERROR_INSUFFICIENT_BUFFER;
    const auto suffix = std::wstring(L"\\AppData\\Roaming\\") + name + L"\\config\\" + name + L"2.toml";
    const auto path = std::wstring(windows) + L"\\ServiceProfiles\\LocalService" + suffix;
    auto attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
        return error;
    }
    std::ifstream file(path.c_str());
    if (!file) return ERROR_OPEN_FAILED;
    preference = ReadStopOption(file);
    return file.bad() ? ERROR_READ_FAULT : ERROR_SUCCESS;
}

HRESULT Install(LPWSTR data) {
    LPCWSTR fields[4] = {data};
    for (int i = 1; i < 4; ++i) {
        auto sep = wcschr(data, L'|');
        if (!sep) return E_INVALIDARG;
        *sep = 0;
        fields[i] = data = sep + 1;
    }
    PriorState prior = PriorState::Unknown;
    if (!wcscmp(fields[1], L"running")) prior = PriorState::Running;
    if (!wcscmp(fields[1], L"stopped")) prior = PriorState::Stopped;
    if (!wcscmp(fields[1], L"missing")) prior = PriorState::Missing;
    bool outgoing = !wcscmp(fields[2], L"outgoing");
    StopPreference preference = !wcscmp(fields[2], L"stop") ? StopPreference::Stop : StopPreference::Unset;
    if (!outgoing && preference == StopPreference::Unset) {
        auto error = ReadPreference(fields[0], preference);
        if (error) {
            WcaLog(LOGMSG_STANDARD, "Cannot read saved service preference (%lu); rolling back.", error);
            return HRESULT_FROM_WIN32(error);
        }
    }
    auto goal = InstallServiceGoal(prior, preference, outgoing);
    if (goal == ServiceGoal::Fail) return E_UNEXPECTED;
    const auto display = std::wstring(fields[0]) + L" Service";
    Registration spec{fields[0], fields[3], display.c_str()};
    if (goal == ServiceGoal::LeaveMissing || goal == ServiceGoal::KeepStopped) spec.startType = SERVICE_DEMAND_START;
    return HRESULT_FROM_WIN32(Ensure(spec, goal, false));
}

UINT Finish(HRESULT hr) {
    if (FAILED(hr)) WcaLog(LOGMSG_STANDARD, "Service transaction failed: 0x%08lx", hr);
    return WcaFinalize(SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE);
}
} // namespace

UINT __stdcall CaptureService(MSIHANDLE install) {
    HRESULT hr = WcaInitialize(install, "CaptureService");
    if (SUCCEEDED(hr)) hr = Capture(install);
    return Finish(hr);
}

UINT __stdcall RestoreService(MSIHANDLE install) {
    WcaString data;
    HRESULT hr = WcaInitialize(install, "RestoreService");
    if (SUCCEEDED(hr)) hr = WcaGetProperty(L"CustomActionData", &data.value);
    if (SUCCEEDED(hr)) hr = Restore(data.value);
    return Finish(hr);
}

UINT __stdcall StopServiceForSetup(MSIHANDLE install) {
    WcaString data;
    HRESULT hr = WcaInitialize(install, "StopServiceForSetup");
    if (SUCCEEDED(hr)) hr = WcaGetProperty(L"CustomActionData", &data.value);
    if (SUCCEEDED(hr)) hr = HRESULT_FROM_WIN32(Quiesce(data.value));
    return Finish(hr);
}

UINT __stdcall CreateStartService(MSIHANDLE install) {
    WcaString data;
    HRESULT hr = WcaInitialize(install, "CreateStartService");
    if (SUCCEEDED(hr)) hr = WcaGetProperty(L"CustomActionData", &data.value);
    if (SUCCEEDED(hr)) hr = Install(data.value);
    return Finish(hr);
}

UINT __stdcall CheckServiceForTray(MSIHANDLE install) {
    WcaString name;
    HRESULT hr = WcaInitialize(install, "CheckServiceForTray");
    if (SUCCEEDED(hr)) hr = WcaGetProperty(L"ProductName", &name.value);
    if (FAILED(hr)) return Finish(hr);
    Handle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle);
    if (manager) {
        Handle service(OpenServiceW(manager.get(), name.value, SERVICE_QUERY_STATUS), CloseServiceHandle);
        SERVICE_STATUS status{};
        if (!service && GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST)
            hr = WcaSetProperty(L"TrayServiceState", L"stopped");
        else if (service && QueryServiceStatus(service.get(), &status)) {
            auto state = State(status.dwCurrentState);
            if (state != PriorState::Unknown)
                hr = WcaSetProperty(L"TrayServiceState", state == PriorState::Running ? L"running" : L"stopped");
        }
    }
    return Finish(hr);
}
