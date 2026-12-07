"""Static checks on the authored MSI tables. Run with python res/msi/test_exe_migration.py."""
from pathlib import Path
import unittest
import json
import sys
from xml.etree import ElementTree as ET


LEGACY_KEY = r"Software\Microsoft\Windows\CurrentVersion\Uninstall\$(var.Product)"
VIEWS = (("64", "APP_WINDOWS_INSTALLER"), ("32", "APP_WINDOWS_INSTALLER32"))
EXE_MARKER = 'APP_WINDOWS_INSTALLER="#0" OR APP_WINDOWS_INSTALLER32="#0"'

# Windows Installer CustomAction.Type values. Checked DLL=1; deferred=0x400;
# rollback=0x100; system context=0x800; hidden data=0x2000; ignore result=0x40.
OWN = "NOT UPGRADINGPRODUCTCODE"
APPLY = 'NOT (REMOVE~="ALL") AND ' + OWN
STOPPED = 'TrayServiceState="stopped"'
DLL = "Custom_Actions_Dll"
# (Type, Source, Target). The DLL entry is an independent expectation, including
# the rollback row that intentionally uses the same native stop function.
SERVICE_ACTIONS = {
    "CaptureService": (1, DLL, "CaptureService"),
    "RestoreService": (11521, DLL, "RestoreService"),
    "StopServiceForSetup": (3073, DLL, "StopServiceForSetup"),
    "UndoServiceStart": (3329, DLL, "StopServiceForSetup"),
    "CreateStartService": (3073, DLL, "CreateStartService"),
    "CheckServiceForTray": (65, DLL, "CheckServiceForTray"),
    "TryDeleteStartupShortcut": (65, DLL, "TryDeleteStartupShortcut"),
    "StopServiceForSetup.SetParam": (51, "StopServiceForSetup", "$(var.Product)|[REMOVE]"),
    "UndoServiceStart.SetParam": (51, "UndoServiceStart", "$(var.Product)|[UndoServiceRemove]"),
    "CreateStartService.SetParam": (51, "CreateStartService",
        '$(var.Product)|[PriorServiceState]|[ServiceStartPolicy]|"[INSTALLFOLDER_INNER]$(var.Product).exe" --service'),
    "TryDeleteStartupShortcut.SetParam": (51, "ShortcutName", "$(var.Product) Tray"),
    "ServiceRollbackDisabled": (19, "", "!(loc.ServiceRollbackDisabled)"),
}
# Position constraint and condition in the execute sequence.
SERVICE_SEQUENCE = {
    "CaptureService": ("Before", "InstallValidate", OWN),
    "ServiceRollbackDisabled": ("Before", "RestoreService", "RestoreService AND RollbackDisabled"),
    "RestoreService": ("Sequence", "1510", "RestoreService"),
    "StopServiceForSetup.SetParam": ("Before", "StopServiceForSetup", OWN),
    "StopServiceForSetup": ("Sequence", "1515", OWN),
    "UndoServiceStart.SetParam": ("Before", "UndoServiceStart", APPLY),
    "UndoServiceStart": ("Before", "CreateStartService", APPLY),
    "CreateStartService.SetParam": ("Before", "CreateStartService", APPLY),
    "CreateStartService": ("Before", "InstallFinalize", APPLY),
    "CheckServiceForTray": ("After", "InstallFinalize", APPLY),
    "TryDeleteStartupShortcut.SetParam": ("After", "CheckServiceForTray", STOPPED),
    "TryDeleteStartupShortcut": ("After", "TryDeleteStartupShortcut.SetParam", STOPPED),
}
SERVICE_ORDER = ("CaptureService", "InstallValidate", "InstallInitialize", "ServiceRollbackDisabled",
    "RestoreService", "StopServiceForSetup", "InstallExecute", "RemoveExistingProducts",
    "RemoveFiles", "InstallFiles", "UndoServiceStart", "CreateStartService", "InstallFinalize", "CheckServiceForTray")


def authored_action(row):
    if row.get("Property"):
        kind, source, target = 51, row.get("Property"), row.get("Value")
    elif row.get("Error"):
        kind, source, target = 19, "", row.get("Error")
    else:
        kind, source, target = 1, row.get("BinaryRef"), row.get("DllEntry")
    kind += {"immediate": 0, "deferred": 1024, "rollback": 1280}[row.get("Execute", "immediate")]
    if row.get("Impersonate") == "no":
        kind += 2048
    if row.get("HideTarget") == "yes":
        kind += 8192
    kind += {"check": 0, "ignore": 64}[row.get("Return", "check")]
    return (kind, source, target)


class ExeMigration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.wix = ET.Element("package")
        for path in Path(__file__).with_name("Package").rglob("*.wx[si]"):
            cls.wix.append(ET.parse(path).getroot())

    def test_self_install_is_not_blocked_in_either_sequence(self):
        for attr, value in (("Action", "BlockSelfInstalledApp"), ("Dialog", "UI_AnotherAppDialog"),
                            ("Id", "BlockSelfInstalledApp"), ("Id", "UI_AnotherAppDialog")):
            self.assertIsNone(self.wix.find(f".//*[@{attr}='{value}']"))

    def test_only_exe_migration_forces_replacement_before_costing(self):
        setters = self.wix.findall(".//{*}SetProperty[@Id='REINSTALLMODE']")
        self.assertEqual(len(setters), 1)
        setter = setters[0]
        self.assertEqual(setter.get("Condition"), f"NOT Installed AND NOT WIX_UPGRADE_DETECTED AND ({EXE_MARKER})")
        self.assertEqual(setter.get("Value"), "amus")
        # WiX puts the same Before constraint in InstallUISequence and InstallExecuteSequence.
        self.assertEqual(setter.get("Sequence"), "both")
        self.assertEqual(setter.get("Before"), "CostInitialize")

    def test_migration_searches_keep_their_standard_sequence(self):
        for action in ("AppSearch", "FindRelatedProducts"):
            for element in self.wix.findall(f".//{{*}}{action}"):
                self.assertFalse({"Before", "After", "Sequence"} & element.attrib.keys(),
                                 f"Recheck {action} ordering before costing: {element.attrib}")

    def test_exe_folder_is_only_a_named_file_cleanup_target(self):
        searches = self.wix.findall(f".//{{*}}Property/{{*}}RegistrySearch[@Root='HKLM'][@Key='{LEGACY_KEY}'][@Name='InstallLocation']/..")
        self.assertCountEqual([p.get("Id") for p in searches], ["LEGACY_INSTALL_FOLDER64", "LEGACY_INSTALL_FOLDER32"])
        for view, _ in VIEWS:
            folder = "LEGACY_INSTALL_FOLDER" + view
            for element in self.wix.iter():
                for attr, value in element.attrib.items():
                    if folder in value:
                        with self.subTest(view=view, element=element.get("Id"), attr=attr):
                            self.assertIn((element.tag.split("}")[-1], element.get("Id"), attr), (
                                ("Property", folder, "Id"),
                                ("Component", "RemoveExeFolderUninstall" + view, "Condition"),
                                ("RemoveFile", "RemoveExeFolderLink" + view, "Property"),
                                ("RemoveFile", "RemoveExeMeta" + view, "Property"),
                            ))

    def test_removes_only_named_exe_files_and_legacy_registration(self):
        group = "RemoveExeUninstallShortcuts"
        self.assertIsNotNone(self.wix.find(f".//{{*}}ComponentGroupRef[@Id='{group}']"))
        cleanup = self.wix.find(f".//{{*}}ComponentGroup[@Id='{group}']")
        start_menu = cleanup.find("{*}Component[@Id='RemoveExeStartMenuUninstall']")
        self.assertEqual(start_menu.get("Condition"), EXE_MARKER)
        self.assertEqual(start_menu.get("Transitive"), "yes")
        self.assertIsNotNone(start_menu.find("{*}RemoveFile[@Directory='App.StartMenu'][@Name='Uninstall $(var.Product).lnk'][@On='install']"))
        self.assertIsNotNone(start_menu.find("{*}RemoveFile[@Directory='StartupFolder'][@Name='$(var.Product) Tray.lnk'][@On='install']"))
        tray = self.wix.find(".//{*}StandardDirectory[@Id='StartupFolder']/{*}Component[{*}Shortcut]")
        self.assertEqual(tray.get("Condition"), 'STARTUPSHORTCUTS = 1 AND (NOT CC_CONNECTION_TYPE="outgoing")')
        for view, marker in VIEWS:
            with self.subTest(view=view):
                folder = "LEGACY_INSTALL_FOLDER" + view
                for prop, value in ((folder, "InstallLocation"), (marker, "WindowsInstaller")):
                    search = self.wix.find(f".//{{*}}Property[@Id='{prop}']/{{*}}RegistrySearch")
                    self.assertEqual((search.get("Root"), search.get("Key"), search.get("Name"),
                                      search.get("Bitness")), ("HKLM", LEGACY_KEY, value, "always" + view))
                component_id = "Product.Registry.RemoveLegacyUninstall" + view
                self.assertIsNotNone(self.wix.find(f".//{{*}}ComponentRef[@Id='{component_id}']"))
                component = self.wix.find(f".//{{*}}Component[@Id='{component_id}']")
                self.assertEqual(component.get("Condition"), f'{marker}="#0" OR {marker}="#1"')
                self.assertEqual(component.get("Transitive"), "yes")
                self.assertEqual(component.get("Bitness"), "always" + view)
                self.assertIsNotNone(component.find(f"{{*}}RemoveRegistryKey[@Root='HKLM'][@Key='{LEGACY_KEY}'][@Action='removeOnInstall']"))
                folder_cleanup = cleanup.find(f"{{*}}Component[@Id='RemoveExeFolderUninstall{view}']")
                self.assertEqual(folder_cleanup.get("Condition"),
                                 rf'{marker}="#0" AND ({folder} ~>> "\$(var.Product)" OR {folder} ~>> "\$(var.Product)\")')
                self.assertEqual(folder_cleanup.get("Transitive"), "yes")
                self.assertIsNotNone(folder_cleanup.find(f"{{*}}RemoveFile[@Property='{folder}'][@Name='meta.toml'][@On='install']"))
                self.assertIsNotNone(folder_cleanup.find(f"{{*}}RemoveFile[@Property='{folder}'][@Name='Uninstall $(var.Product).lnk'][@On='install']"))

    def test_broker_is_removed_on_msi_uninstall(self):
        app = self.wix.find(".//{*}DirectoryRef[@Id='INSTALLFOLDER_INNER']/{*}Component[@Id='App.exe']")
        self.assertIsNotNone(app.find("{*}RemoveFile[@Name='RuntimeBroker_rustdesk.exe'][@On='uninstall']"))
        seq = self.wix.find(".//{*}InstallExecuteSequence/{*}Custom[@Action='RemoveRuntimeGeneratedFiles']")
        self.assertEqual((seq.get("Before"), seq.get("Condition")),
                         ("RemoveFiles", 'Installed AND (REMOVE="ALL" OR UPGRADINGPRODUCTCODE)'))
        cpp = Path(__file__).with_name("CustomActions") / "CustomActions.cpp"
        self.assertIn('DeleteRuntimeGeneratedFile(installFolder, L"RuntimeBroker_rustdesk.exe");',
                      cpp.read_text(encoding="utf-8-sig"))

    def test_lock_dialogs_give_conditional_restart_guidance(self):
        loc = ET.parse(Path(__file__).with_name("Package") / "Language" / "Package.en-us.wxl")
        for key, guidance in (("FilesInUseText", "may ask you to restart"),
                              ("MsiRMFilesInUseText", "setup will tell you if a restart is needed"),
                              ("MsiRMFilesInUseDontUseRM", "restart only if setup asks")):
            with self.subTest(key=key):
                text = loc.find(f".//{{*}}String[@Id='{key}']").get("Value").lower()
                self.assertIn(guidance, text)
                self.assertNotRegex(text, r"(?:reboot|restart) (?:will be|is) required")

    def test_service_actions_call_the_expected_entry_with_the_expected_type(self):
        exports = (Path(__file__).parent / "CustomActions" / "CustomActions.def").read_text().split()
        for action, expected in SERVICE_ACTIONS.items():
            with self.subTest(action=action):
                rows = self.wix.findall(f".//{{*}}CustomAction[@Id='{action}']")
                self.assertEqual(len(rows), 1)
                self.assertEqual(authored_action(rows[0]), expected)
                if expected[1] == DLL:
                    self.assertIn(expected[2], exports)

    def test_service_action_sequence_and_conditions(self):
        for action, (relation, position, condition) in SERVICE_SEQUENCE.items():
            with self.subTest(action=action):
                rows = self.wix.findall(f".//{{*}}InstallExecuteSequence/{{*}}Custom[@Action='{action}']")
                self.assertEqual(len(rows), 1)
                self.assertEqual(rows[0].attrib, {"Action": action, relation: position, "Condition": condition})
        flush = self.wix.find(".//{*}InstallExecuteSequence/{*}InstallExecute")
        self.assertEqual(flush.attrib, {"Sequence": "1520"})
        self.assertEqual(self.wix.find(".//{*}MajorUpgrade").get("Schedule"), "afterInstallExecute")
        for old in ("TryStopDeleteService", "RemoveReplacementService", "SetPropertyServiceStop",
                    "RequireRunningService", "SetPropertyIsServiceRunning"):
            self.assertIsNone(self.wix.find(f".//{{*}}Custom[@Action='{old}']"))

    def check_linked_service_tables(self, tables):
        actions, sequence = tables["actions"], tables["sequence"]
        for action, (kind, source, target) in SERVICE_ACTIONS.items():
            with self.subTest(action=action):
                if action == "ServiceRollbackDisabled":
                    target = "Setup needs Windows Installer rollback enabled to protect the existing service."
                self.assertEqual(actions[action], [kind, source, target.replace("$(var.Product)", tables["product"])])
        for action, (relation, anchor, condition) in SERVICE_SEQUENCE.items():
            with self.subTest(action=action):
                number, actual = sequence[action]
                self.assertEqual(actual, condition)
                if relation == "Sequence":
                    self.assertEqual(number, int(anchor))
                elif relation == "Before":
                    self.assertLess(number, sequence[anchor][0])
                else:
                    self.assertGreater(number, sequence[anchor][0])
        self.assertEqual(sequence["InstallExecute"][0], 1520)
        numbers = [sequence[action][0] for action in SERVICE_ORDER]
        self.assertEqual(numbers, sorted(set(numbers)))


if __name__ == "__main__":
    if sys.argv[1:2] == ["--linked"]:
        tables = json.loads(Path(sys.argv.pop(2)).read_text(encoding="utf-8-sig"))
        sys.argv.pop(1)
        ExeMigration.test_linked_service_tables = lambda self: self.check_linked_service_tables(tables)
    unittest.main()
