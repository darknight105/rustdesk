"""Static checks on the authored MSI tables. Run with python res/msi/test_exe_migration.py."""
from pathlib import Path
import unittest
from xml.etree import ElementTree as ET


class ExeMigration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.wix = ET.Element("package")
        for path in Path(__file__).with_name("Package").rglob("*.wxs"):
            cls.wix.append(ET.parse(path).getroot())

    def test_self_install_is_not_blocked_in_either_sequence(self):
        for attr, value in (("Action", "BlockSelfInstalledApp"), ("Dialog", "UI_AnotherAppDialog"),
                            ("Id", "BlockSelfInstalledApp"), ("Id", "UI_AnotherAppDialog")):
            self.assertIsNone(self.wix.find(f".//*[@{attr}='{value}']"))

    def test_removes_only_the_exe_uninstall_links_and_legacy_registration(self):
        group = "RemoveExeUninstallShortcuts"
        self.assertIsNotNone(self.wix.find(f".//{{*}}ComponentGroupRef[@Id='{group}']"))
        cleanup = self.wix.find(f".//{{*}}ComponentGroup[@Id='{group}']")
        start_menu = cleanup.find(".//{*}RemoveFile[@Directory='App.StartMenu']")
        legacy_key = r"Software\Microsoft\Windows\CurrentVersion\Uninstall\$(var.Product)"
        for view, marker in (("64", "APP_WINDOWS_INSTALLER"), ("32", "APP_WINDOWS_INSTALLER32")):
            with self.subTest(view=view):
                folder = "LEGACY_INSTALL_FOLDER" + view
                for prop, value in ((folder, "InstallLocation"), (marker, "WindowsInstaller")):
                    search = self.wix.find(f".//{{*}}Property[@Id='{prop}']/{{*}}RegistrySearch")
                    self.assertEqual((search.get("Root"), search.get("Key"), search.get("Name"),
                                      search.get("Bitness")), ("HKLM", legacy_key, value, "always" + view))
                component_id = "Product.Registry.RemoveLegacyUninstall" + view
                self.assertIsNotNone(self.wix.find(f".//{{*}}ComponentRef[@Id='{component_id}']"))
                component = self.wix.find(f".//{{*}}Component[@Id='{component_id}']")
                self.assertEqual(component.get("Condition"), f'{marker}="#0" OR {marker}="#1"')
                self.assertEqual(component.get("Bitness"), "always" + view)
                self.assertIsNotNone(component.find(f"{{*}}RemoveRegistryKey[@Root='HKLM'][@Key='{legacy_key}'][@Action='removeOnInstall']"))
                condition = f'{marker}="#0" AND {folder}'
                link = cleanup.find(f".//{{*}}Component[@Condition='{condition}']/{{*}}RemoveFile[@Property='{folder}']")
                for row in (start_menu, link):
                    self.assertEqual((row.get("Name"), row.get("On")), ("Uninstall $(var.Product).lnk", "install"))
                target = self.wix.find(f".//{{*}}SetProperty[@Id='INSTALLFOLDER'][@Value='[{folder}]']")
                self.assertIn(f'{marker}="#0"', target.get("Condition"))
                self.assertIn(f'{folder} ~>> "\\$(var.Product)"', target.get("Condition"))


if __name__ == "__main__":
    unittest.main()
