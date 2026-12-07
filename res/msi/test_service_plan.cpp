// Run in a Visual Studio developer shell: cl /EHsc /std:c++14 test_service_plan.cpp && test_service_plan
#include "CustomActions/ServicePlan.h"
#include <cassert>
#include <sstream>
#include <iostream>
#include <windows.h>
#include <msiquery.h>
#pragma comment(lib, "msi.lib")

// Open the linked package as a read-only session. No installation action runs.
std::wstring Condition(MSIHANDLE db, const wchar_t* action) {
    PMSIHANDLE view, row;
    auto sql = std::wstring(L"SELECT `Condition` FROM `InstallExecuteSequence` WHERE `Action`='") + action + L"'";
    assert(MsiDatabaseOpenViewW(db, sql.c_str(), &view) == ERROR_SUCCESS);
    assert(MsiViewExecute(view, 0) == ERROR_SUCCESS && MsiViewFetch(view, &row) == ERROR_SUCCESS);
    wchar_t text[256];
    DWORD count = ARRAYSIZE(text);
    assert(MsiRecordGetStringW(row, 1, text, &count) == ERROR_SUCCESS);
    return text;
}

void CheckOperations(const wchar_t* path) {
    PMSIHANDLE session;
    assert(MsiOpenPackageExW(path, MSIOPENPACKAGEFLAGS_IGNOREMACHINESTATE, &session) == ERROR_SUCCESS);
    PMSIHANDLE db = MsiGetActiveDatabase(session);
    const auto stop = Condition(db, L"StopServiceForSetup");
    const auto start = Condition(db, L"CreateStartService");
    const auto restore = Condition(db, L"RestoreService");
    const auto capture = Condition(db, L"CaptureService");
    auto queued = [&](const std::wstring& condition) {
        return MsiEvaluateConditionW(session, condition.c_str()) == MSICONDITION_TRUE;
    };
    struct Scenario {
        const wchar_t *installed, *upgrade, *remove, *nested;
        bool shouldStop, shouldDelete, shouldApply;
    };
    const Scenario scenarios[] = {
        {L"", L"", L"", L"", true, false, true},          // fresh
        {L"1", L"", L"", L"", true, false, true},         // repair
        {L"", L"old", L"", L"", true, false, true},       // incoming major upgrade
        {L"1", L"", L"ALL", L"", true, true, false},      // standalone uninstall
        {L"1", L"", L"ALL", L"new", false, false, false}, // outgoing nested MSI
    };
    for (const auto& mode : scenarios) {
        assert(!MsiSetPropertyW(session, L"Installed", mode.installed));
        assert(!MsiSetPropertyW(session, L"WIX_UPGRADE_DETECTED", mode.upgrade));
        assert(!MsiSetPropertyW(session, L"REMOVE", mode.remove));
        assert(!MsiSetPropertyW(session, L"UPGRADINGPRODUCTCODE", mode.nested));
        assert(queued(stop) == mode.shouldStop);
        assert((queued(stop) && DeleteForRemoval(mode.remove)) == mode.shouldDelete);
        assert(queued(start) == mode.shouldApply);
        for (auto prior : {PriorState::Missing, PriorState::Stopped, PriorState::Running, PriorState::Unknown}) {
            bool hasSnapshot = prior == PriorState::Stopped || prior == PriorState::Running;
            assert(!MsiSetPropertyW(session, L"RestoreService", queued(capture) && hasSnapshot ? L"snapshot" : L""));
            assert(queued(restore) == (mode.shouldStop && hasSnapshot));
            for (auto pref : {StopPreference::Unset, StopPreference::Stop, StopPreference::Start}) {
                auto goal = InstallServiceGoal(prior, pref, false);
                bool requiresRunning = queued(start) && goal == ServiceGoal::StartAndVerify;
                assert(requiresRunning == (mode.shouldApply && prior == PriorState::Running && pref != StopPreference::Stop));
            }
        }
    }
    std::cout << "5 linked installation scenarios x 4 captured states x 3 preferences passed\n";
}

int wmain(int argc, wchar_t** argv) {
    assert(argc == 1 || argc == 2);
    if (argc == 2) CheckOperations(argv[1]);
    using P = StopPreference;
    using S = PriorState;
    using G = ServiceGoal;
    // Fresh install, repair, migration and upgrade use the same finish action.
    const G expected[][3] = {
        {G::Start,          G::LeaveMissing, G::Start},          // Missing
        {G::KeepStopped,    G::KeepStopped,  G::Start},          // Stopped
        {G::StartAndVerify, G::KeepStopped,  G::StartAndVerify}, // Running / START_PENDING
        {G::Fail,           G::Fail,         G::Fail},           // Unknown
    };
    for (auto prior : {S::Missing, S::Stopped, S::Running, S::Unknown}) {
        for (auto pref : {P::Unset, P::Stop, P::Start}) {
            assert(InstallServiceGoal(prior, pref, false) == expected[int(prior)][int(pref)]);
            auto outgoing = prior == S::Unknown ? G::Fail : G::LeaveMissing;
            assert(InstallServiceGoal(prior, pref, true) == outgoing);
        }
    }
    assert(DeleteForRemoval(L"ALL"));
    assert(DeleteForRemoval(L"all"));
    assert(!DeleteForRemoval(L""));
    assert(!DeleteForRemoval(L"Feature"));
    std::istringstream saved("[other]\nstop-service='N'\n[options]\nstop-service-extra='N'\nstop-service = \"Y\" # selected\n");
    assert(ReadStopOption(saved) == P::Stop);
    std::istringstream start("[options]\nstop-service = 'N'\n");
    assert(ReadStopOption(start) == P::Start);
    std::istringstream absent("[options]\n[other]\nstop-service='Y'\n");
    assert(ReadStopOption(absent) == P::Unset);
    std::cout << "24 inbound/outgoing decisions, 4 removal cases and 3 preference fixtures passed\n";
}
