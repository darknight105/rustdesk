"""Static checks on the authored MSI tables. Run with python res/msi/test_exe_migration.py."""
from pathlib import Path
import unittest
from xml.etree import ElementTree as ET


LEGACY_KEY = r"Software\Microsoft\Windows\CurrentVersion\Uninstall\$(var.Product)"
VIEWS = (("64", "APP_WINDOWS_INSTALLER"), ("32", "APP_WINDOWS_INSTALLER32"))
EXE_MARKER = 'APP_WINDOWS_INSTALLER="#0" OR APP_WINDOWS_INSTALLER32="#0"'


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
                              ("MsiRMFilesInUseText", "restart is usually unnecessary"),
                              ("MsiRMFilesInUseDontUseRM", "restart only if setup asks")):
            with self.subTest(key=key):
                text = loc.find(f".//{{*}}String[@Id='{key}']").get("Value").lower()
                self.assertIn(guidance, text)
                self.assertNotRegex(text, r"(?:reboot|restart) (?:will be|is) required")

    def test_service_rollback_precedes_old_product_and_file_changes(self):
        sequence = self.wix.find(".//{*}InstallExecuteSequence/{*}Custom[@Action='CaptureService']")
        self.assertEqual((sequence.get("Before"), sequence.get("Condition")),
                         ("InstallValidate", 'NOT (REMOVE~="ALL")'))
        for action, before, condition in (
            ("ServiceRollbackDisabled", "RestoreService", "RestoreService AND RollbackDisabled"),
            ("TryStopDeleteService", "RemoveRuntimeGeneratedFiles.SetParam", None),
            ("RemoveRuntimeGeneratedFiles.SetParam", "RemoveRuntimeGeneratedFiles",
             'Installed AND (REMOVE="ALL" OR UPGRADINGPRODUCTCODE)'),
        ):
            row = self.wix.find(f".//{{*}}InstallExecuteSequence/{{*}}Custom[@Action='{action}']")
            self.assertEqual((row.get("Before"), row.get("Condition")), (before, condition))
        restore = self.wix.find(".//{*}InstallExecuteSequence/{*}Custom[@Action='RestoreService']")
        flush = self.wix.find(".//{*}InstallExecuteSequence/{*}InstallExecute")
        self.assertEqual(restore.get("Condition"), "RestoreService")
        self.assertTrue(1500 < int(restore.get("Sequence")) < int(flush.get("Sequence")) < 1600)
        self.assertEqual(self.wix.find(".//{*}MajorUpgrade").get("Schedule"), "afterInstallExecute")

    def test_service_start_and_rollback_actions_are_checked(self):
        for action, execution, impersonate in (("CaptureService", "immediate", None),
                                               ("RestoreService", "rollback", "no"),
                                               ("RemoveReplacementService", "rollback", "no"),
                                               ("RequireRunningService", "deferred", "no")):
            ca = self.wix.find(f".//{{*}}CustomAction[@Id='{action}']")
            self.assertEqual((ca.get("DllEntry"), ca.get("Execute"), ca.get("Impersonate"), ca.get("Return")),
                             (action, execution, impersonate, "check"))
        start = """NOT (REMOVE~="ALL") AND NOT (STOP_SERVICE="'Y'") AND NOT (CC_CONNECTION_TYPE="outgoing")"""
        required = "PriorServiceRunning AND " + start
        for action, before, condition in (
            ("RemoveReplacementService.SetParam", "RemoveReplacementService", start),
            ("RemoveReplacementService", "CreateStartService", start),
            ("CreateStartService.SetParam", "CreateStartService", start),
            ("CreateStartService", "RequireRunningService", start),
            ("RequireRunningService.SetParam", "RequireRunningService", required),
            ("RequireRunningService", "InstallFinalize", required),
        ):
            row = self.wix.find(f".//{{*}}InstallExecuteSequence/{{*}}Custom[@Action='{action}']")
            self.assertEqual((row.get("Before"), row.get("Condition")), (before, condition))
        for action, value in (("RemoveReplacementService", "$(var.Product)"),
                              ("RequireRunningService", '$(var.Product)|"[INSTALLFOLDER_INNER]$(var.Product).exe" --service')):
            setter = self.wix.find(f".//{{*}}CustomAction[@Id='{action}.SetParam']")
            self.assertEqual((setter.get("Property"), setter.get("Value")), (action, value))


if __name__ == "__main__":
    unittest.main()
