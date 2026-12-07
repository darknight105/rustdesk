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

    def test_exe_folder_is_only_a_shortcut_cleanup_target(self):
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
                            ))

    def test_removes_only_the_exe_uninstall_links_and_legacy_registration(self):
        group = "RemoveExeUninstallShortcuts"
        self.assertIsNotNone(self.wix.find(f".//{{*}}ComponentGroupRef[@Id='{group}']"))
        cleanup = self.wix.find(f".//{{*}}ComponentGroup[@Id='{group}']")
        start_menu = cleanup.find("{*}Component[@Id='RemoveExeStartMenuUninstall']")
        self.assertEqual(start_menu.get("Condition"), EXE_MARKER)
        self.assertEqual(start_menu.get("Transitive"), "yes")
        self.assertIsNotNone(start_menu.find("{*}RemoveFile[@Directory='App.StartMenu'][@Name='Uninstall $(var.Product).lnk'][@On='install']"))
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
                self.assertIsNotNone(folder_cleanup.find(f"{{*}}RemoveFile[@Property='{folder}'][@Name='Uninstall $(var.Product).lnk'][@On='install']"))


if __name__ == "__main__":
    unittest.main()
