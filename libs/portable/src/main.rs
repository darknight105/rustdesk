#![windows_subsystem = "windows"]

use std::{
    path::{Path, PathBuf},
    process::{Command, Stdio},
};

use bin_reader::{normalize_path, BinaryReader};

pub mod bin_reader;
#[cfg(windows)]
mod ui;

#[cfg(windows)]
const APP_METADATA: &[u8] = include_bytes!("../app_metadata.toml");
#[cfg(not(windows))]
const APP_METADATA: &[u8] = &[];
const APP_METADATA_CONFIG: &str = "meta.toml";
const META_LINE_PREFIX_TIMESTAMP: &str = "timestamp = ";
const META_LINE_PREFIX_FILE: &str = "file = ";
const APP_PREFIX: &str = "rustdesk";
#[cfg(windows)]
const VERIFIED_UPDATE_FILE_PREFIX: &str = "rustdesk-verified-";
const APPNAME_RUNTIME_ENV_KEY: &str = "RUSTDESK_APPNAME";
#[cfg(windows)]
const SET_FOREGROUND_WINDOW_ENV_KEY: &str = "SET_FOREGROUND_WINDOW";

// The extraction directory follows whatever executable the payload asks for, so a
// custom client gets its own directory instead of sharing RustDesk's. Falls back to
// APP_PREFIX when no package is injected, which keeps stock builds unchanged.
fn app_dir_name(exe: &str) -> String {
    Path::new(&exe.replace('\\', "/"))
        .file_stem()
        .and_then(|stem| stem.to_str())
        .map(|stem| stem.trim().to_lowercase())
        .filter(|stem| !stem.is_empty())
        .unwrap_or_else(|| APP_PREFIX.to_owned())
}

fn is_timestamp_matches(dir: &Path, ts: &mut u64) -> bool {
    let Ok(app_metadata) = std::str::from_utf8(APP_METADATA) else {
        return true;
    };
    for line in app_metadata.lines() {
        if line.starts_with(META_LINE_PREFIX_TIMESTAMP) {
            if let Ok(stored_ts) = line.replace(META_LINE_PREFIX_TIMESTAMP, "").parse::<u64>() {
                *ts = stored_ts;
                break;
            }
        }
    }
    if *ts == 0 {
        return true;
    }

    if let Ok(content) = std::fs::read_to_string(dir.join(APP_METADATA_CONFIG)) {
        for line in content.lines() {
            if line.starts_with(META_LINE_PREFIX_TIMESTAMP) {
                if let Ok(stored_ts) = line.replace(META_LINE_PREFIX_TIMESTAMP, "").parse::<u64>() {
                    return *ts == stored_ts;
                }
            }
        }
    }
    false
}

fn write_meta(dir: &Path, ts: u64, package_paths: &[String]) {
    let meta_file = dir.join(APP_METADATA_CONFIG);
    let mut content = format!("{}{}\n", META_LINE_PREFIX_TIMESTAMP, ts);
    for path in package_paths {
        content.push_str(&format!("{}{}\n", META_LINE_PREFIX_FILE, path));
    }
    // Ignore is ok here
    let _ = std::fs::write(meta_file, content);
}

fn previous_package_files(dir: &Path) -> Vec<String> {
    let Ok(content) = std::fs::read_to_string(dir.join(APP_METADATA_CONFIG)) else {
        return Vec::new();
    };
    content
        .lines()
        .filter_map(|line| line.strip_prefix(META_LINE_PREFIX_FILE))
        .map(|path| path.trim().to_owned())
        .collect()
}

// meta.toml is plain text in a user-writable directory, and it now drives deletion,
// so the path is rebuilt from plain components rather than joined as written. A
// prefix, root or parent component would otherwise escape the extraction directory:
// Path::join replaces the base entirely when given an absolute path.
fn resolve_within(dir: &Path, relative: &str) -> Option<PathBuf> {
    use std::path::Component;
    let mut path = dir.to_path_buf();
    let mut any = false;
    for component in Path::new(&relative.replace('\\', "/")).components() {
        match component {
            Component::Normal(part) => {
                // A drive-relative name like "C:x" parses as Normal, and only a
                // Windows host would classify "C:/..." as a Prefix, so the colon is
                // rejected outright rather than relying on the host's parser.
                if part.to_string_lossy().contains(':') {
                    return None;
                }
                path.push(part);
                any = true;
            }
            Component::CurDir => {}
            _ => return None,
        }
    }
    if any {
        Some(path)
    } else {
        None
    }
}

// A customer who drops a branding asset gets a package without it, and the file
// would otherwise linger in an existing extraction and keep being used. The wipe
// cannot cover this: it is keyed on the packer's build timestamp, which is now the
// same for every customer of a release.
fn remove_dropped_package_files_with<F>(
    dir: &Path,
    current: &[String],
    mut remove_file: F,
) -> Vec<String>
where
    F: FnMut(&Path) -> std::io::Result<()>,
{
    let keep: std::collections::HashSet<String> =
        current.iter().map(|p| normalize_path(p)).collect();
    let mut failed = Vec::new();
    for previous in previous_package_files(dir) {
        if keep.contains(&normalize_path(&previous)) {
            continue;
        }
        let Some(path) = resolve_within(dir, &previous) else {
            continue;
        };
        if path.is_file() {
            println!("removing dropped {}", previous);
            if let Err(error) = remove_file(&path) {
                eprintln!("failed to remove dropped {}: {}", previous, error);
                failed.push(previous);
            }
        }
    }
    failed
}

fn remove_dropped_package_files(dir: &Path, current: &[String]) -> Vec<String> {
    remove_dropped_package_files_with(dir, current, |path| std::fs::remove_file(path))
}

fn setup(
    reader: BinaryReader,
    dir: Option<PathBuf>,
    clear: bool,
    _args: &Vec<String>,
    _ui: &mut bool,
) -> Option<PathBuf> {
    let dir = if let Some(dir) = dir {
        dir
    } else {
        // home dir
        if let Some(dir) = dirs::data_local_dir() {
            dir.join(app_dir_name(&reader.exe))
        } else {
            eprintln!("not found data local dir");
            return None;
        }
    };

    let mut ts = 0;
    if clear || !is_timestamp_matches(&dir, &mut ts) {
        #[cfg(windows)]
        if _args.is_empty() {
            *_ui = true;
            ui::setup();
        }
        std::fs::remove_dir_all(&dir).ok();
    }
    let mut metadata_paths = reader.package_paths.clone();
    metadata_paths.extend(remove_dropped_package_files(&dir, &reader.package_paths));
    for file in reader.files.iter() {
        file.write_to_file(&dir);
    }
    write_meta(&dir, ts, &metadata_paths);
    #[cfg(windows)]
    win::copy_runtime_broker(&dir);
    #[cfg(linux)]
    reader.configure_permission(&dir);
    Some(dir.join(&reader.exe))
}

fn use_null_stdio() -> bool {
    #[cfg(windows)]
    {
        // When running in CMD on Windows 7, using Stdio::inherit() with spawn returns an "invalid handle" error.
        // Since using Stdio::null() didn’t cause any issues, and determining whether the program is launched from CMD or by double-clicking would require calling more APIs during startup, we also use Stdio::null() when launched by double-clicking on Windows 7.
        let is_windows_7 = is_windows_7();
        println!("is windows7: {}", is_windows_7);
        return is_windows_7;
    }
    #[cfg(not(windows))]
    false
}

#[cfg(windows)]
fn is_windows_7() -> bool {
    use windows::Wdk::System::SystemServices::RtlGetVersion;
    use windows::Win32::System::SystemInformation::OSVERSIONINFOW;

    unsafe {
        let mut version_info = OSVERSIONINFOW::default();
        version_info.dwOSVersionInfoSize = std::mem::size_of::<OSVERSIONINFOW>() as u32;

        if RtlGetVersion(&mut version_info).is_ok() {
            // Windows 7 is version 6.1
            println!(
                "Windows version: {}.{}",
                version_info.dwMajorVersion, version_info.dwMinorVersion
            );
            return version_info.dwMajorVersion == 6 && version_info.dwMinorVersion == 1;
        }
    }
    false
}

#[cfg(any(windows, test))]
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum InstallMode {
    Silent,
    Gui,
}

#[cfg(any(windows, test))]
fn install_mode(args: &[String], click_setup: bool) -> Result<Option<InstallMode>, &'static str> {
    // core_main handles connection commands and --noinstall before CLI dispatch.
    if args.iter().any(|arg| {
        matches!(
            arg.as_str(),
            "--noinstall"
                | "--connect"
                | "--play"
                | "--file-transfer"
                | "--view-camera"
                | "--port-forward"
                | "--terminal"
                | "--terminal-admin"
                | "--rdp"
        )
    }) {
        return Ok(None);
    }
    let command = args.iter().map(String::as_str).find(|arg| {
        !matches!(
            *arg,
            "--no-server" | "--quick_support" | "--elevate" | "--run-as-system"
        )
    });
    if command == Some("--silent-install")
        && args
            .iter()
            .any(|arg| matches!(arg.as_str(), "--elevate" | "--run-as-system"))
    {
        return Err(
            "Silent installation cannot be combined with a portable service bootstrap flag.",
        );
    }
    Ok(match command {
        Some("--silent-install") => Some(InstallMode::Silent),
        Some("--install") => Some(InstallMode::Gui),
        None if click_setup => Some(InstallMode::Gui),
        _ => None,
    })
}

#[cfg(any(windows, test))]
fn refused_install(
    mode: Option<InstallMode>,
    gui_policy_in_payload: bool,
    msi_installed: impl FnOnce() -> bool,
) -> Option<InstallMode> {
    match mode {
        Some(InstallMode::Gui) if gui_policy_in_payload => None,
        Some(mode) if msi_installed() => Some(mode),
        _ => None,
    }
}

fn execute(path: PathBuf, args: Vec<String>, _ui: bool) {
    println!("executing {}", path.display());
    // setup env
    let exe = std::env::current_exe().unwrap_or_default();
    let exe_name = exe.file_name().unwrap_or_default();
    // run executable
    let mut cmd = Command::new(path);
    cmd.args(&args);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(winapi::um::winbase::CREATE_NO_WINDOW);
        if _ui {
            cmd.env(SET_FOREGROUND_WINDOW_ENV_KEY, "1");
        }
    }

    cmd.env(APPNAME_RUNTIME_ENV_KEY, exe_name);
    if use_null_stdio() {
        cmd.stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null());
    } else {
        cmd.stdin(Stdio::inherit())
            .stdout(Stdio::inherit())
            .stderr(Stdio::inherit());
    }
    #[cfg(windows)]
    if install_mode(&args, false) == Ok(Some(InstallMode::Silent)) {
        cmd.env("RUSTDESK_WAITING_INSTALLER_PID", std::process::id().to_string());
        match cmd.status() {
            Ok(status) => std::process::exit(status.code().unwrap_or(1)),
            Err(err) => {
                eprintln!("Failed to run the silent installer: {err}");
                std::process::exit(1);
            }
        }
    }
    let _child = cmd.spawn();

    #[cfg(windows)]
    if _ui {
        match _child {
            Ok(child) => unsafe {
                winapi::um::winuser::AllowSetForegroundWindow(child.id() as u32);
            },
            Err(e) => {
                eprintln!("{:?}", e);
            }
        }
    }
}

fn main() -> Result<(), String> {
    let mut args = Vec::new();
    let mut arg_exe = Default::default();
    let mut i = 0;
    for arg in std::env::args() {
        if i == 0 {
            arg_exe = arg.clone();
        } else {
            args.push(arg);
        }
        i += 1;
    }
    let click_setup = args.is_empty() && arg_exe.to_lowercase().ends_with("install.exe");
    #[cfg(windows)]
    let quick_support = args.is_empty() && win::is_quick_support_exe(&arg_exe);
    #[cfg(not(windows))]
    let quick_support = false;

    #[cfg(windows)]
    if args.first().is_some_and(|arg| arg == "--update") {
        if let Err(err) = win::schedule_verified_update_cleanup() {
            eprintln!("Failed to schedule verified update file cleanup: {}", err);
        }
    }

    let mut ui = false;
    #[cfg(windows)]
    let mode = install_mode(&args, click_setup)?;
    let reader = BinaryReader::new()?;
    #[cfg(windows)]
    // Signed custom settings can turn --install into an ordinary portable launch.
    let gui_policy_in_payload = mode == Some(InstallMode::Gui)
        && reader.files.iter().any(|f| normalize_path(&f.path) == "custom.txt");
    #[cfg(windows)]
    if let Some(refused) = refused_install(mode, gui_policy_in_payload, || {
        win::msi_installed(&app_dir_name(&reader.exe))
    }) {
        let message = win::msi_required_message();
        if refused == InstallMode::Gui {
            native_windows_gui::simple_message(&app_dir_name(&reader.exe), message);
        }
        return Err(message.to_owned());
    }
    #[cfg(windows)]
    let clear = click_setup || mode == Some(InstallMode::Silent);
    #[cfg(not(windows))]
    let clear = click_setup || args.iter().any(|arg| arg == "--silent-install");
    if let Some(exe) = setup(
        reader,
        None,
        clear,
        &args,
        &mut ui,
    ) {
        if click_setup {
            args = vec!["--install".to_owned()];
        } else if quick_support {
            args = vec!["--quick_support".to_owned()];
        }
        execute(exe, args, ui);
    } else {
        return Err("Could not prepare the portable application directory".to_owned());
    }
    Ok(())
}

#[cfg(windows)]
mod win {
    use std::{fs, os::windows::process::CommandExt, path::Path, process::Command};

    // Used for privacy mode(magnifier impl).
    pub const RUNTIME_BROKER_EXE: &'static str = "C:\\Windows\\System32\\RuntimeBroker.exe";
    pub const WIN_TOPMOST_INJECTED_PROCESS_EXE: &'static str = "RuntimeBroker_rustdesk.exe";

    pub(super) fn msi_installed(product: &str) -> bool {
        use std::io::ErrorKind;
        use winreg::{enums::HKEY_LOCAL_MACHINE, RegKey};
        let machine = RegKey::predef(HKEY_LOCAL_MACHINE);
        msi_owner(product, |path| {
            let key = match machine.open_subkey(path) {
                Ok(key) => key,
                Err(err) if err.kind() == ErrorKind::NotFound => return Ok(None),
                Err(err) => return Err(err),
            };
            let location = match key.get_value::<String, _>("InstallLocation") {
                Ok(location) => location,
                Err(err) if err.kind() == ErrorKind::NotFound => String::new(),
                Err(err) => return Err(err),
            };
            Ok(Some((
                location,
                key.get_value::<u32, _>("WindowsInstaller").ok(),
            )))
        })
    }

    fn msi_owner(
        product: &str,
        mut read: impl FnMut(&str) -> std::io::Result<Option<(String, Option<u32>)>>,
    ) -> bool {
        // Match get_valid_subkey's order and native registry view. Even its final
        // fallback needs a location for the wrapper to refuse before extraction.
        let uninstall = r"Microsoft\Windows\CurrentVersion\Uninstall";
        let is1 = "{54E86BC2-6C85-41F3-A9EB-1A94AC9B1F93}_is1";
        for key in [
            format!(r"Software\{product}\InstallState\{product}"),
            format!(r"Software\{uninstall}\{is1}"),
            format!(r"Software\Wow6432Node\{uninstall}\{is1}"),
            format!(r"Software\Wow6432Node\{uninstall}\{product}"),
            format!(r"Software\{uninstall}\{product}"),
        ] {
            match read(&key) {
                Ok(None) => continue,
                Ok(Some((location, marker))) if !location.is_empty() => return marker == Some(1),
                Ok(Some(_)) => continue,
                Err(_) => return false, // Ambiguous owner. The payload makes the final decision.
            }
        }
        false
    }

    #[test]
    fn active_exe_and_orphaned_msi_use_payload_precedence() {
        let probe = |msi_location: &str, exe_marker| {
            msi_owner("example", |key| {
                Ok(match key {
                    r"Software\example\InstallState\example" => {
                        Some((msi_location.to_owned(), Some(1)))
                    }
                    r"Software\Wow6432Node\Microsoft\Windows\CurrentVersion\Uninstall\example" => {
                        Some((r"C:\Example".to_owned(), exe_marker))
                    }
                    r"Software\Microsoft\Windows\CurrentVersion\Uninstall\example" => {
                        Some((r"C:\LowerPriority".to_owned(), Some(1)))
                    }
                    _ => None,
                })
            })
        };
        assert!(!probe("", Some(0)));
        assert!(!probe("", None));
        assert!(probe("", Some(1)));
        assert!(probe(r"C:\Managed", Some(0)));
        assert!(!msi_owner("example", |_| Err(
            std::io::ErrorKind::PermissionDenied.into()
        )));
    }

    pub(super) fn msi_required_message() -> &'static str {
        if unsafe { winapi::um::winnls::GetUserDefaultUILanguage() } & 0x3ff == 4 {
            "这台电脑已通过 MSI 安装。请运行 .msi 文件升级。"
        } else {
            "This PC already uses the MSI installation. Run the .msi file to upgrade."
        }
    }

    pub(super) fn schedule_verified_update_cleanup() -> std::io::Result<()> {
        use windows::{
            core::{HSTRING, PCWSTR},
            Win32::Storage::FileSystem::{MoveFileExW, MOVEFILE_DELAY_UNTIL_REBOOT},
        };

        let current_exe = std::env::current_exe()?;
        let is_verified_update = current_exe
            .file_name()
            .and_then(|name| name.to_str())
            .is_some_and(|name| {
                name.starts_with(super::VERIFIED_UPDATE_FILE_PREFIX) && name.ends_with(".exe")
            });
        if !is_verified_update {
            return Ok(());
        }

        unsafe {
            MoveFileExW(
                &HSTRING::from(current_exe.as_path()),
                PCWSTR::null(),
                MOVEFILE_DELAY_UNTIL_REBOOT,
            )
        }
        .map_err(std::io::Error::other)
    }

    pub(super) fn copy_runtime_broker(dir: &Path) {
        let src = RUNTIME_BROKER_EXE;
        let tgt = WIN_TOPMOST_INJECTED_PROCESS_EXE;
        let target_file = dir.join(tgt);
        if target_file.exists() {
            if let (Ok(src_file), Ok(tgt_file)) = (fs::read(src), fs::read(&target_file)) {
                let src_md5 = format!("{:x}", md5::compute(&src_file));
                let tgt_md5 = format!("{:x}", md5::compute(&tgt_file));
                if src_md5 == tgt_md5 {
                    return;
                }
            }
        }
        let _allow_err = Command::new("taskkill")
            .args(&["/F", "/IM", "RuntimeBroker_rustdesk.exe"])
            .creation_flags(winapi::um::winbase::CREATE_NO_WINDOW)
            .output();
        let _allow_err = std::fs::copy(src, &format!("{}\\{}", dir.to_string_lossy(), tgt));
    }

    /// Check if the executable is a Quick Support version.
    /// Note: This function must be kept in sync with `src/core_main.rs`.
    #[inline]
    pub(super) fn is_quick_support_exe(exe: &str) -> bool {
        let exe = exe.to_lowercase();
        exe.contains("-qs-") || exe.contains("-qs.exe") || exe.contains("_qs.exe")
    }
}

#[cfg(test)]
mod meta_tests {
    use super::*;

    #[test]
    fn refuses_msi_installs_before_unpacking_and_skips_probe_for_other_commands() {
        assert_eq!(
            refused_install(Some(InstallMode::Gui), true, || panic!(
                "custom GUI policy is interpreted by the payload"
            )),
            None
        );
        for mode in [InstallMode::Gui, InstallMode::Silent] {
            assert_eq!(refused_install(Some(mode), false, || true), Some(mode));
            assert_eq!(refused_install(Some(mode), false, || false), None);
        }
        assert_eq!(
            refused_install(None, false, || panic!("non-install probed the registry")),
            None
        );
    }

    #[test]
    fn distinguishes_installs_from_app_launches_and_updates() {
        let mode = |args: &[&str], click| {
            install_mode(
                &args.iter().map(|arg| arg.to_string()).collect::<Vec<_>>(),
                click,
            )
            .unwrap()
        };
        assert_eq!(
            mode(&["--no-server", "--silent-install"], false),
            Some(InstallMode::Silent)
        );
        assert_eq!(
            mode(&["--silent-install", "--debug"], false),
            Some(InstallMode::Silent)
        );
        assert_eq!(
            mode(&["--no-server", "--install"], false),
            Some(InstallMode::Gui)
        );
        assert_eq!(mode(&[], true), Some(InstallMode::Gui));
        for args in [
            vec![],
            vec!["--update"],
            vec!["--update", "--silent-install"],
            vec!["--silent-install", "--noinstall"],
            vec!["--connect", "--silent-install"],
        ] {
            assert_eq!(mode(&args, false), None);
        }
    }

    #[test]
    fn rejects_silent_portable_service_bootstrap() {
        for flag in ["--elevate", "--run-as-system"] {
            for args in [[flag, "--silent-install"], ["--silent-install", flag]] {
                assert!(install_mode(&args.map(str::to_owned), false).is_err());
            }
        }
    }

    #[test]
    fn resolve_within_rejects_paths_that_escape() {
        let base = Path::new("/base");
        assert_eq!(
            resolve_within(base, "./data/logo.png"),
            Some(base.join("data").join("logo.png"))
        );
        assert_eq!(
            resolve_within(base, ".\\data\\logo.png"),
            Some(base.join("data").join("logo.png"))
        );
        // meta.toml is user-writable, so these must not reach remove_file.
        assert_eq!(resolve_within(base, "../../etc/passwd"), None);
        assert_eq!(resolve_within(base, "/etc/passwd"), None);
        assert_eq!(resolve_within(base, "C:\\Windows\\System32\\x.dll"), None);
        assert_eq!(resolve_within(base, "."), None);
        assert_eq!(resolve_within(base, ""), None);
    }
}
