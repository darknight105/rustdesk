#pragma once

#include <Windows.h>
#include <string>

bool AddFirewallRule(bool add, LPWSTR exeName, LPWSTR exeFile);

void UninstallDriver(LPCWSTR hardwareId, BOOL &rebootRequired);

namespace RemotePrinter
{
    // `appName` names the printer and its port. It is passed in rather than compiled
    // in so that a single dll serves every custom client; an empty value keeps the
    // stock "RustDesk Printer" name.
    VOID installUpdatePrinter(const std::wstring& installFolder, const std::wstring& appName);
    VOID uninstallPrinter(const std::wstring& appName);
}
