#pragma once
#include <cwchar>
#include <istream>
#include <string>

enum class PriorState { Missing, Stopped, Running, Unknown };
enum class StopPreference { Unset, Stop, Start };
enum class ServiceGoal { LeaveMissing, KeepStopped, Start, StartAndVerify, Fail };

inline ServiceGoal InstallServiceGoal(PriorState prior, StopPreference preference, bool outgoing) {
    if (prior == PriorState::Unknown) return ServiceGoal::Fail;
    if (outgoing) return ServiceGoal::LeaveMissing;
    if (preference == StopPreference::Stop ||
        (preference == StopPreference::Unset && prior == PriorState::Stopped))
        return prior == PriorState::Missing ? ServiceGoal::LeaveMissing : ServiceGoal::KeepStopped;
    return prior == PriorState::Running ? ServiceGoal::StartAndVerify : ServiceGoal::Start;
}

inline bool DeleteForRemoval(const wchar_t* remove) {
    return !_wcsicmp(remove, L"ALL");
}

inline std::string TrimSetting(const std::string& text) {
    const auto first = text.find_first_not_of(" \t\r");
    return first == std::string::npos ? "" : text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

// RustDesk serializes stop-service as a string in the Config2 options table.
inline StopPreference ReadStopOption(std::istream& input) {
    bool options = false;
    std::string line;
    while (std::getline(input, line)) {
        auto text = TrimSetting(line.substr(0, line.find('#')));
        if (text.empty()) continue;
        if (text.front() == '[') {
            options = text == "[options]";
        } else if (options) {
            auto equals = text.find('=');
            if (equals == std::string::npos) continue;
            auto key = TrimSetting(text.substr(0, equals));
            if (key != "stop-service" && key != "'stop-service'" && key != "\"stop-service\"") continue;
            auto value = TrimSetting(text.substr(equals + 1));
            return value == "'Y'" || value == "\"Y\"" || value == "Y"
                ? StopPreference::Stop : StopPreference::Start;
        }
    }
    return StopPreference::Unset;
}
