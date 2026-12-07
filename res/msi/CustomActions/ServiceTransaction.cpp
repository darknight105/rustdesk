#include "pch.h"
#include <memory>
#include <string>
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

DWORD WaitState(SC_HANDLE service, DWORD wanted) {
    const auto start = GetTickCount64();
    for (;;) {
        SERVICE_STATUS status{};
        if (!QueryServiceStatus(service, &status)) return GetLastError();
        if (status.dwCurrentState == wanted) return ERROR_SUCCESS;
        if (wanted == SERVICE_RUNNING && status.dwCurrentState == SERVICE_STOPPED)
            return status.dwWin32ExitCode ? status.dwWin32ExitCode : ERROR_SERVICE_NOT_ACTIVE;
        if (GetTickCount64() - start >= TimeoutMs) return ERROR_TIMEOUT;
        Sleep(100);
    }
}

DWORD RemoveReplacement(LPCWSTR name) {
    Handle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle);
    if (!manager) return GetLastError();
    Handle service(OpenServiceW(manager.get(), name, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE), CloseServiceHandle);
    if (!service) {
        DWORD error = GetLastError();
        if (error == ERROR_SERVICE_DOES_NOT_EXIST) return ERROR_SUCCESS;
        if (error != ERROR_SERVICE_MARKED_FOR_DELETE) return error;
    } else {
        SERVICE_STATUS status{};
        if (!QueryServiceStatus(service.get(), &status)) return GetLastError();
        if (status.dwCurrentState != SERVICE_STOPPED) {
            if (status.dwCurrentState != SERVICE_STOP_PENDING &&
                !ControlService(service.get(), SERVICE_CONTROL_STOP, &status) &&
                GetLastError() != ERROR_SERVICE_NOT_ACTIVE) return GetLastError();
            DWORD error = WaitState(service.get(), SERVICE_STOPPED);
            if (error != ERROR_SUCCESS) return error;
        }
        if (!DeleteService(service.get()) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE)
            return GetLastError();
        service.reset();
    }
    const auto start = GetTickCount64();
    for (;;) {
        Handle probe(OpenServiceW(manager.get(), name, SERVICE_QUERY_STATUS), CloseServiceHandle);
        if (!probe) {
            DWORD error = GetLastError();
            if (error == ERROR_SERVICE_DOES_NOT_EXIST) return ERROR_SUCCESS;
            if (error != ERROR_SERVICE_MARKED_FOR_DELETE) return error;
        }
        if (GetTickCount64() - start >= TimeoutMs) return ERROR_TIMEOUT;
        Sleep(100);
    }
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

HRESULT Capture(MSIHANDLE install) {
    WcaString name, data;
    HRESULT hr = WcaGetProperty(L"ProductName", &name.value);
    if (FAILED(hr)) return hr;
    Handle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle);
    if (!manager) return HRESULT_FROM_WIN32(GetLastError());
    Handle service(OpenServiceW(manager.get(), name.value, SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG), CloseServiceHandle);
    if (!service) {
        DWORD error = GetLastError();
        return error == ERROR_SERVICE_DOES_NOT_EXIST ? S_OK : HRESULT_FROM_WIN32(error);
    }
    SERVICE_STATUS status{};
    if (!QueryServiceStatus(service.get(), &status)) return HRESULT_FROM_WIN32(GetLastError());
    const bool running = status.dwCurrentState == SERVICE_RUNNING || status.dwCurrentState == SERVICE_START_PENDING;
    std::vector<BYTE> buffer;
    DWORD error = ReadServiceConfig(service.get(), buffer);
    if (error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);
    auto config = reinterpret_cast<const QUERY_SERVICE_CONFIGW*>(buffer.data());

    // SCM cannot return a managed account's password. Keep its registration intact.
    auto account = config->lpServiceStartName;
    if (config->dwServiceType != SERVICE_WIN32_OWN_PROCESS || !account ||
        (_wcsicmp(account, L"LocalSystem") && _wcsicmp(account, L"NT AUTHORITY\\LocalService") &&
         _wcsicmp(account, L"NT AUTHORITY\\NetworkService"))) {
        WcaLog(LOGMSG_STANDARD, "Cannot roll back this service type or logon account. Service was not modified.");
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    }
    // Capture only SCM-owned values. InstallLocation and public MSI properties must
    // never become the command line of the restored LocalSystem service.
    const LPCWSTR fields[] = {name.value, config->lpBinaryPathName, config->lpDisplayName,
        account, config->lpLoadOrderGroup ? config->lpLoadOrderGroup : L""};
    for (LPCWSTR value : fields) {
        if (wcschr(value, 128)) return E_INVALIDARG;
        hr = WcaWriteStringToCaData(value, &data.value);
        if (FAILED(hr)) return hr;
    }
    for (int value : {static_cast<int>(config->dwStartType), static_cast<int>(config->dwErrorControl), int(running)}) {
        hr = WcaWriteIntegerToCaData(value, &data.value);
        if (FAILED(hr)) return hr;
    }
    for (auto dep = config->lpDependencies; dep && *dep; dep += wcslen(dep) + 1) {
        if (wcschr(dep, 128)) return E_INVALIDARG;
        hr = WcaWriteStringToCaData(dep, &data.value);
        if (FAILED(hr)) return hr;
    }
    hr = HRESULT_FROM_WIN32(MsiSetPropertyW(install, L"RestoreService", data.value));
    if (FAILED(hr)) return hr;
    return HRESULT_FROM_WIN32(MsiSetPropertyW(install, L"PriorServiceRunning", running ? L"1" : nullptr));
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
    Handle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE), CloseServiceHandle);
    if (!manager) return HRESULT_FROM_WIN32(GetLastError());
    const DWORD access = SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG;
    Handle service(OpenServiceW(manager.get(), name.value, access), CloseServiceHandle);
    if (service) {
        // A nested MSI may recreate a service at a different path. An untouched
        // original, on the other hand, needs no registration changes.
        std::vector<BYTE> buffer;
        DWORD error = ReadServiceConfig(service.get(), buffer);
        if (error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);
        auto cfg = reinterpret_cast<const QUERY_SERVICE_CONFIGW*>(buffer.data());
        if (_wcsicmp(cfg->lpBinaryPathName, image.value) || _wcsicmp(cfg->lpServiceStartName, account.value)
            || cfg->dwStartType != static_cast<DWORD>(startType)) {
            service.reset();
            error = RemoveReplacement(name.value);
            if (error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);
        }
    } else {
        DWORD error = GetLastError();
        if (error == ERROR_SERVICE_MARKED_FOR_DELETE) error = RemoveReplacement(name.value);
        if (error != ERROR_SERVICE_DOES_NOT_EXIST && error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);
    }
    if (!service) {
        service.reset(CreateServiceW(manager.get(), name.value, display.value, access,
            SERVICE_WIN32_OWN_PROCESS, startType, errorControl, image.value, group.value, nullptr,
            dependencies.empty() ? nullptr : dependencies.c_str(), account.value, nullptr));
        if (!service) return HRESULT_FROM_WIN32(GetLastError());
    }
    if (!running) {
        SERVICE_STATUS status{};
        if (!ControlService(service.get(), SERVICE_CONTROL_STOP, &status) && GetLastError() != ERROR_SERVICE_NOT_ACTIVE)
            return HRESULT_FROM_WIN32(GetLastError());
        return HRESULT_FROM_WIN32(WaitState(service.get(), SERVICE_STOPPED));
    }
    if (!StartServiceW(service.get(), 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
        return HRESULT_FROM_WIN32(GetLastError());
    return HRESULT_FROM_WIN32(WaitState(service.get(), SERVICE_RUNNING));
}

HRESULT RequireRunning(LPWSTR name) {
    LPWSTR image = wcschr(name, L'|');
    if (!image) return E_INVALIDARG;
    *image++ = L'\0';
    Handle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle);
    if (!manager) return HRESULT_FROM_WIN32(GetLastError());
    // The compatibility fallback launches sc asynchronously. Give it a bounded
    // interval to reach RUNNING, including time for a marked service to disappear.
    const auto start = GetTickCount64();
    for (;;) {
        Handle service(OpenServiceW(manager.get(), name, SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG), CloseServiceHandle);
        if (service) {
            SERVICE_STATUS status{};
            if (!QueryServiceStatus(service.get(), &status)) return HRESULT_FROM_WIN32(GetLastError());
            if (status.dwCurrentState == SERVICE_RUNNING) {
                std::vector<BYTE> buffer;
                DWORD error = ReadServiceConfig(service.get(), buffer);
                if (error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);
                auto cfg = reinterpret_cast<const QUERY_SERVICE_CONFIGW*>(buffer.data());
                return _wcsicmp(cfg->lpBinaryPathName, image) == 0 ? S_OK : E_UNEXPECTED;
            }
        } else {
            DWORD error = GetLastError();
            if (error != ERROR_SERVICE_DOES_NOT_EXIST && error != ERROR_SERVICE_MARKED_FOR_DELETE)
                return HRESULT_FROM_WIN32(error);
        }
        if (GetTickCount64() - start >= TimeoutMs) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        Sleep(100);
    }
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

UINT __stdcall RemoveReplacementService(MSIHANDLE install) {
    WcaString name;
    HRESULT hr = WcaInitialize(install, "RemoveReplacementService");
    if (SUCCEEDED(hr)) hr = WcaGetProperty(L"CustomActionData", &name.value);
    if (SUCCEEDED(hr)) hr = HRESULT_FROM_WIN32(RemoveReplacement(name.value));
    return Finish(hr);
}

UINT __stdcall RequireRunningService(MSIHANDLE install) {
    WcaString name;
    HRESULT hr = WcaInitialize(install, "RequireRunningService");
    if (SUCCEEDED(hr)) hr = WcaGetProperty(L"CustomActionData", &name.value);
    if (SUCCEEDED(hr)) hr = RequireRunning(name.value);
    return Finish(hr);
}
