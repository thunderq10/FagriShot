// SPDX-License-Identifier: GPL-3.0-or-later
//! Exchange the installed files for the version that fagrishot/updates.py has made ready in `.update`.
//!
//! `.update/plan.json` names the entries of the player's folder that belong to the package. One after the other moves to
//! `.update/old`, and its successor comes from `.update/new`. The launcher itself is exchanged last and in one step. Until the
//! launcher in the player's folder is the new one, an interrupted exchange is undone at the next start; from then on the new
//! version is installed. Every step is a rename on one drive: no file is ever half written, and nothing is deleted here.
//!
//! The work is done by a copy of the new launcher, because Windows does not let a running program be replaced. `begin` and
//! `recover` belong to the installed version, `apply` to the next one: the plan and the call of the helper have to stay as they are.

use std::fs::{self, File, TryLockError};
use std::io;
use std::path::{Path, PathBuf};
use std::process::{Child, Command};
use std::time::{Duration, Instant};

pub const APPLY: &str = "--apply-update";
const AREA: &str = ".update";
const LAUNCHER: &str = "FagriShotLauncher.exe";
const HELPER: &str = "FagriShotUpdate.exe";
const EXCHANGE: &str = "exchange.lock";
const REASON: &str = "failed.txt";
const INTERRUPTED: &str = "The update was interrupted.";
const PATIENCE: Duration = Duration::from_secs(20);
const IN_USE: &str = "Close the game or wait until the build has finished, then update.";

/// The old and the new name of one entry. Usually they are the same; one is missing where a version adds or drops an entry.
type Pair = (Option<String>, Option<String>);

struct Plan { pairs: Vec<Pair>, before: String, after: String, told: bool }

fn exists(path: &Path) -> bool { fs::symlink_metadata(path).is_ok() }

/// Size and CRC-32 of a launcher, to tell the old one from the new one. updates.py writes the same into the plan.
fn mark(launcher: &Path) -> String {
    let Ok(data) = fs::read(launcher) else { return String::new() };
    let crc = !data.iter().fold(!0u32, |crc, byte| (0..8).fold(crc ^ u32::from(*byte), |c, _| if c & 1 == 1 { (c >> 1) ^ 0xEDB8_8320 } else { c >> 1 }));
    format!("{}-{crc:08x}", data.len())
}

fn plan(root: &Path) -> Option<Plan> {
    let text = fs::read(root.join(AREA).join("plan.json")).ok()?;
    let plan: serde_json::Value = serde_json::from_slice(&text).ok()?;
    let names = |key: &str| -> Option<Vec<String>> {
        plan[key].as_array()?.iter().map(|name| {
            let name = name.as_str()?;
            let plain = !name.is_empty() && !name.contains(['/', '\\', ':']) && !name.ends_with(['.', ' '])
                && !name.eq_ignore_ascii_case(AREA) && !name.eq_ignore_ascii_case(LAUNCHER);
            plain.then(|| name.to_owned())
        }).collect()
    };
    let (old, mut new) = (names("old")?, names("new")?);
    let mut pairs: Vec<Pair> = old.into_iter().map(|name| {
        let successor = new.iter().position(|n| n.eq_ignore_ascii_case(&name)).map(|at| new.remove(at));
        (Some(name), successor)
    }).collect();
    pairs.extend(new.into_iter().map(|name| (None, Some(name))));
    let launcher = |at: usize| plan["launcher"][at].as_str().map(str::to_owned);
    let (before, after) = (launcher(0)?, launcher(1)?);
    let told = plan["told"].as_bool().unwrap_or(false);        // The new version has run since.
    (!pairs.is_empty() && !after.is_empty()).then_some(Plan { pairs, before, after, told })
}

/// The exchange has begun and is not finished: the launcher is still the old one. What is left in `.update/new` proves nothing,
/// because a virus scanner may have removed the new launcher from it. A third launcher means that the player has extracted
/// another version over this folder.
pub fn interrupted(root: &Path) -> bool {
    let area = root.join(AREA);
    if !exists(&area.join("old")) || !exists(&area.join("plan.json")) { return false; }
    let Some(plan) = plan(root) else { return true };
    if plan.told { return false; }
    if plan.before == plan.after {
        // Two versions with the same launcher. Then the other entries have to tell.
        return plan.pairs.iter().filter_map(|pair| pair.1.as_ref()).any(|name| exists(&area.join("new").join(name)));
    }
    let launcher = mark(&root.join(LAUNCHER));
    launcher == plan.before || launcher.is_empty()
}

/// A virus scanner or a program that is just closing may hold a file for a moment.
fn patiently(until: Instant, what: &str, mut step: impl FnMut() -> io::Result<()>) -> Result<(), String> {
    loop {
        match step() {
            Ok(()) => return Ok(()),
            Err(e) if matches!(e.raw_os_error(), Some(5 | 32 | 33)) && Instant::now() < until => std::thread::sleep(Duration::from_millis(150)),
            Err(e) if matches!(e.raw_os_error(), Some(5 | 32 | 33)) => {
                return Err(format!("Another program is using {what} in the FagriShot folder. Close it, then update."));
            }
            Err(e) => return Err(format!("Windows could not exchange {what} in the FagriShot folder: {e}")),
        }
    }
}

fn exchange(root: &Path, pairs: &[Pair], until: Instant) -> Result<(), String> {
    let (old, new) = (root.join(AREA).join("old"), root.join(AREA).join("new"));
    let failed = |e: io::Error| format!("Windows could not prepare the exchange of the files: {e}");
    fs::create_dir_all(&old).map_err(failed)?;
    for (before, after) in pairs {
        if let Some(name) = before {
            let here = root.join(name);
            if exists(&here) { patiently(until, name, || step(&here, &old.join(name)))?; }
        }
        if let Some(name) = after {
            let here = root.join(name);
            // Only something of the player's own can be here now, and that is never moved.
            if exists(&here) { return Err(format!("There already is something named {name} in the FagriShot folder.")); }
            patiently(until, name, || step(&new.join(name), &here))?;
        }
    }
    patiently(until, LAUNCHER, || step(&new.join(LAUNCHER), &root.join(LAUNCHER)))
}

/// Put everything back. It can stop at any point and be started again. Says whether there was something to put back.
fn undo(root: &Path, pairs: &[Pair], until: Instant) -> Result<bool, String> {
    let (mut aside, mut any) = (None, false);
    let (old, new) = (root.join(AREA).join("old"), root.join(AREA).join("new"));
    for (before, after) in pairs.iter().rev() {
        let moved = before.as_ref().is_some_and(|name| exists(&old.join(name)));
        if let Some(name) = after {
            let (here, there) = (root.join(name), new.join(name));
            if (moved || before.is_none()) && exists(&here) && !exists(&there) { patiently(until, name, || step(&here, &there))?; }
        }
        if let (true, Some(name)) = (moved, before) {
            let here = root.join(name);
            if exists(&here) {
                // Not from this exchange: the player has extracted something here since. It may be all they have of it.
                let folder = match &aside { Some(folder) => folder, None => aside.insert(set_aside(root)?) };
                patiently(until, name, || step(&here, &folder.join(name)))?;
            }
            patiently(until, name, || step(&old.join(name), &here))?;
            any = true;
        }
    }
    let _ = fs::remove_dir(old);        // It is empty now.
    Ok(any)
}

fn set_aside(root: &Path) -> Result<PathBuf, String> {
    let folder = (1..).map(|n| root.join(format!("kept-from-update-{n}"))).find(|folder| !exists(folder)).unwrap_or_default();
    fs::create_dir(&folder).map(|()| folder).map_err(|e| format!("Windows could not exchange files in the FagriShot folder: {e}"))
}

fn step(from: &Path, to: &Path) -> io::Result<()> {
    #[cfg(test)]
    tests::before_step()?;
    fs::rename(from, to)
}

/// Locks as in storage.py. Windows gives them back when the program that holds them ends.
fn lock(folder: &Path, name: &str, patience: Duration) -> Result<File, String> {
    let failed = |e: io::Error| format!("Could not open {name}: {e}");
    fs::create_dir_all(folder).map_err(failed)?;
    let file = File::options().read(true).append(true).create(true).open(folder.join(name)).map_err(failed)?;
    let until = Instant::now() + patience;
    loop {
        match file.try_lock() {
            Ok(()) => return Ok(file),
            Err(TryLockError::WouldBlock) if Instant::now() < until => std::thread::sleep(Duration::from_millis(100)),
            Err(TryLockError::WouldBlock) => return Err(if name == "build.lock" { IN_USE.into() } else { format!("Another FagriShot operation is using {name}. Wait for it to finish.") }),
            Err(TryLockError::Error(e)) => return Err(failed(e)),
        }
    }
}

fn state() -> Result<PathBuf, String> {
    std::env::var_os("LOCALAPPDATA").map(|local| PathBuf::from(local).join("FagriShot/build")).filter(|p| p.is_absolute())
        .ok_or_else(|| "Windows LOCALAPPDATA must point to an absolute user-data directory.".into())
}

fn install(root: &Path, state: &Path, patience: Duration) -> Result<(), String> {
    let _mine = lock(&root.join(AREA), EXCHANGE, patience)?;        // In the folder itself, because another Windows user may open it as well.
    let _update = lock(state, "update.lock", patience)?;
    let _build = lock(state, "build.lock", patience.min(Duration::from_secs(5)))?;      // A running game or build holds it.
    if exists(&root.join(AREA).join("old")) { return Err("An earlier update has not been finished.".into()); }
    let Plan { pairs, .. } = plan(root).ok_or("The prepared update is incomplete.")?;
    let until = Instant::now() + patience;
    // Every FagriShot window of this folder has to be closed: Windows opens a running program for reading only.
    let launcher = root.join(LAUNCHER);
    if let Ok(about) = fs::metadata(&launcher) {
        let mut rights = about.permissions();
        #[allow(clippy::permissions_set_readonly_false)]
        rights.set_readonly(false);
        let _ = fs::set_permissions(&launcher, rights);
        patiently(until, "a FagriShot window", || File::options().write(true).open(&launcher).map(drop))
            .map_err(|_| "Another FagriShot window is still open. Close it, then update.".to_owned())?;
    }
    exchange(root, &pairs, until).map_err(|reason| match undo(root, &pairs, Instant::now() + patience) {
        Ok(_) => reason,
        Err(held) => format!("{reason} {held}"),
    })
}

fn tell(root: &Path, message: &str) {
    let _ = fs::write(root.join(AREA).join(REASON), message);       // updates.py passes it on to the window.
}

/// A drive that is not a real one, such as a RAM disk, may not know the final path of a file. Its plain path has to do then.
fn same(one: &Path, other: &Path) -> bool {
    match (one.canonicalize(), other.canonicalize()) {
        (Ok(one), Ok(other)) => one == other,
        _ => one.to_string_lossy().eq_ignore_ascii_case(&other.to_string_lossy()),
    }
}

/// The work of the helper: `FagriShotUpdate.exe --apply-update <player folder> <text to show>`.
pub fn apply(args: &[String]) -> i32 {
    let [root, text @ ..] = args else { return 2 };
    let root = PathBuf::from(root);
    // The helper only ever works on the folder it lies in.
    if !std::env::current_exe().is_ok_and(|exe| exe.parent().is_some_and(|here| same(here, &root.join(AREA)))) { return 2; }
    #[cfg(windows)]
    let dialog = super::direct_play::progress::Dialog::show(text.first().map_or("Updating FagriShot…", String::as_str));
    let result = state().and_then(|state| install(&root, &state, PATIENCE));
    match &result {
        Ok(()) => { let _ = fs::remove_file(root.join(AREA).join(REASON)); }
        Err(message) => tell(&root, message),
    }
    #[cfg(windows)]
    drop(dialog);
    // The new version opens, or the old one with the reason.
    if start(Command::new(root.join(LAUNCHER)).current_dir(&root)).is_err() {
        super::alarm(result.as_ref().err().map_or("FagriShot was updated. Open FagriShotLauncher.exe to start it.", String::as_str));
        return 1;
    }
    i32::from(result.is_err())
}

fn start(command: &mut Command) -> io::Result<Child> {
    let child = command.spawn()?;
    #[cfg(windows)]
    unsafe {
        // The next window may come to the front, as this one was.
        let _ = windows::Win32::UI::WindowsAndMessaging::AllowSetForegroundWindow(windows::Win32::UI::WindowsAndMessaging::ASFW_ANY);
    }
    Ok(child)
}

/// Called by the open window when an update is ready. The window closes right after it.
pub fn begin(root: &Path, text: &str) -> Result<(), String> {
    let area = root.join(AREA);
    if plan(root).is_none() || !exists(&area.join("new").join(LAUNCHER)) { return Err("The prepared update is incomplete.".into()); }
    let outside = std::env::var_os("SystemRoot").map_or_else(|| root.to_owned(), PathBuf::from);
    // If the helper never gets to say anything, the next window says this.
    tell(root, INTERRUPTED);
    let failed = |e: String| { let _ = fs::remove_file(area.join(REASON)); format!("Windows did not start the update. A virus scanner may have stopped it. ({e})") };
    let mut helper = start(Command::new(area.join(HELPER)).arg(APPLY).arg(root).arg(text).current_dir(outside)).map_err(|e| failed(e.to_string()))?;
    // It usually waits for this window to close. It may be done already if this window belongs to the copy beside the built game.
    // If it has gone without a word, something such as a virus scanner has ended it.
    for _ in 0..10 {
        std::thread::sleep(Duration::from_millis(100));
        if let Ok(Some(status)) = helper.try_wait() {
            let silent = fs::read_to_string(area.join(REASON)).is_ok_and(|text| text == INTERRUPTED);
            return if silent { Err(failed(status.to_string())) } else { Ok(()) };
        }
    }
    Ok(())
}

pub enum Found { Nothing, Undone, Running }

/// At every start: undo an exchange that a power cut or a crash stopped halfway.
pub fn recover(root: &Path) -> Result<Found, String> { recover_in(root, PATIENCE) }

fn recover_in(root: &Path, patience: Duration) -> Result<Found, String> {
    if !interrupted(root) { return Ok(Found::Nothing); }
    const HALFWAY: &str = "The last update stopped halfway.";
    // The helper is at work. It opens the launcher itself, and it can only finish once this one has gone.
    let _mine = match lock(&root.join(AREA), EXCHANGE, Duration::ZERO) {
        Ok(held) => held,
        Err(reason) if reason.starts_with("Another FagriShot operation") => return Ok(Found::Running),
        Err(reason) => return Err(format!("{HALFWAY} {reason}")),
    };
    if !interrupted(root) { return Ok(Found::Nothing); }
    let Some(Plan { pairs, .. }) = plan(root) else {
        return Err(format!("{HALFWAY} Its plan is damaged. Extract the FagriShot ZIP into a new folder. Your saves, settings and mods are safe."));
    };
    let any = undo(root, &pairs, Instant::now() + patience).map_err(|reason| format!("{HALFWAY} {reason} Then open FagriShot again."))?;
    if any { tell(root, INTERRUPTED); }
    Ok(Found::Undone)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::Cell;
    use std::collections::BTreeMap;

    thread_local!(static STEPS: Cell<Option<usize>> = const { Cell::new(None) });

    /// Stop after a number of steps, as if the power had failed.
    pub fn before_step() -> io::Result<()> {
        STEPS.with(|left| match left.get() {
            Some(0) => Err(io::Error::other("stopped")),
            Some(n) => { left.set(Some(n - 1)); Ok(()) }
            None => Ok(()),
        })
    }

    struct Folder(PathBuf);
    impl Drop for Folder { fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); } }

    fn write(path: &Path, text: &str) {
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, text).unwrap();
    }

    /// An installed version 1 with files of the player's beside and inside it, and a version 2 that is ready.
    /// Version 2 drops `gone.txt`, brings `added` and writes `Docs` with a capital letter.
    fn player(name: &str) -> Folder {
        let root = std::env::current_exe().unwrap().parent().unwrap().join(format!("update-test-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        for (file, text) in [(LAUNCHER, "1"), ("player-package.json", "list 1"), ("gone.txt", "1"), ("docs/a.md", "1"), ("docs/mine.txt", "player"),
                             ("tools/python/python.exe", "1"), ("exefs/main", "game"), ("upscalers/streamline/sl.dll", "nvidia")] {
            write(&root.join(file), text);
        }
        let new = root.join(AREA).join("new");
        for (file, text) in [(LAUNCHER, "2"), ("player-package.json", "list 2"), ("Docs/a.md", "2"), ("tools/python/python.exe", "2"), ("added/b", "2")] {
            write(&new.join(file), text);
        }
        let marks = [mark(&root.join(LAUNCHER)), mark(&new.join(LAUNCHER))];
        write(&root.join(AREA).join("plan.json"), &format!(r#"{{"schema":1,"from":"1.0.0","to":"2.0.0","launcher":["{}","{}"],"old":["docs","gone.txt","player-package.json","tools"],"new":["Docs","added","player-package.json","tools"]}}"#, marks[0], marks[1]));
        Folder(root)
    }

    /// Every file of the player's folder outside `.update`, with its content.
    fn files(root: &Path) -> BTreeMap<String, String> {
        fn visit(root: &Path, folder: &Path, out: &mut BTreeMap<String, String>) {
            for entry in fs::read_dir(folder).unwrap().map(Result::unwrap) {
                let path = entry.path();
                if path.file_name().unwrap() == AREA { continue; }
                if path.is_dir() { visit(root, &path, out); } else {
                    out.insert(path.strip_prefix(root).unwrap().to_string_lossy().replace('\\', "/"), fs::read_to_string(&path).unwrap_or_default());
                }
            }
        }
        let mut out = BTreeMap::new();
        visit(root, root, &mut out);
        out
    }

    const SHORT: Duration = Duration::from_millis(400);

    #[test]
    fn installs_the_new_version_and_leaves_what_is_not_its_own() {
        let folder = player("install");
        let root = &folder.0;
        install(root, &root.join("state"), SHORT).unwrap();
        let after = files(root);
        assert_eq!(after[LAUNCHER], "2");
        assert_eq!((after["Docs/a.md"].as_str(), after["added/b"].as_str(), after["tools/python/python.exe"].as_str()), ("2", "2", "2"));
        assert_eq!((after["exefs/main"].as_str(), after["upscalers/streamline/sl.dll"].as_str()), ("game", "nvidia"));
        assert!(!after.contains_key("gone.txt"));
        // The player's file inside a folder of the package waits in old, from where updates.py brings it back.
        assert_eq!(fs::read_to_string(root.join(AREA).join("old/docs/mine.txt")).unwrap(), "player");
        assert!(!interrupted(root));
    }

    #[test]
    fn an_exchange_stopped_at_any_step_is_undone_at_the_next_start() {
        let mut total = 0;
        for stop in 0.. {
            let folder = player(&format!("stop{stop}"));
            let root = &folder.0;
            let before = files(root);
            let pairs = plan(root).unwrap().pairs;
            STEPS.with(|left| left.set(Some(stop)));
            let done = exchange(root, &pairs, Instant::now()).is_ok();
            STEPS.with(|left| left.set(None));
            if done { total = stop; break; }
            assert!(interrupted(root));
            assert_eq!(fs::read_to_string(root.join(LAUNCHER)).unwrap(), "1", "the launcher is always there");
            // The recovery can be interrupted as well, at every one of its steps.
            for again in 0.. {
                STEPS.with(|left| left.set(Some(again)));
                let whole = undo(root, &pairs, Instant::now()).is_ok();
                STEPS.with(|left| left.set(None));
                if whole { break; }
            }
            assert_eq!(files(root), before, "stopped after {stop} steps");
            assert!(!interrupted(root));
            // The new version is complete again and can still be installed.
            install(root, &root.join("state"), SHORT).unwrap();
            assert_eq!(fs::read_to_string(root.join(LAUNCHER)).unwrap(), "2");
        }
        assert_eq!(total, 9);
    }

    #[test]
    fn a_start_after_a_power_cut_restores_the_old_version_and_says_so() {
        let folder = player("recover");
        let root = &folder.0;
        let before = files(root);
        STEPS.with(|left| left.set(Some(5)));
        exchange(root, &plan(root).unwrap().pairs, Instant::now()).unwrap_err();
        STEPS.with(|left| left.set(None));
        assert!(matches!(recover_in(root, SHORT), Ok(Found::Undone)));
        assert_eq!(files(root), before);
        assert!(root.join(AREA).join("failed.txt").is_file());
        assert!(matches!(recover(root), Ok(Found::Nothing)));
    }

    #[cfg(windows)]
    #[test]
    fn a_file_in_use_stops_the_update_and_everything_goes_back() {
        use std::os::windows::fs::OpenOptionsExt;
        let folder = player("held");
        let root = &folder.0;
        let before = files(root);
        // Open for reading, and nobody else may rename it.
        let held = File::options().read(true).share_mode(1).open(root.join("tools/python/python.exe")).unwrap();
        let reason = install(root, &root.join(AREA).join("state"), SHORT).unwrap_err();
        assert!(reason.contains("Another program is using tools"), "{reason}");
        drop(held);
        assert_eq!(files(root), before);
        // Released in time, it does not matter.
        let held = File::options().read(true).share_mode(1).open(root.join("docs/a.md")).unwrap();
        let waiting = std::thread::spawn(move || { std::thread::sleep(Duration::from_millis(300)); drop(held); });
        install(root, &root.join(AREA).join("state"), Duration::from_secs(10)).unwrap();
        waiting.join().unwrap();
        assert_eq!(files(root)["Docs/a.md"], "2");
    }

    #[test]
    fn a_running_game_keeps_the_old_version() {
        let folder = player("busy");
        let root = &folder.0;
        let (before, state) = (files(root), root.join(AREA).join("state"));
        let playing = lock(&state, "build.lock", SHORT).unwrap();
        assert_eq!(install(root, &state, SHORT).unwrap_err(), IN_USE);
        assert_eq!(files(root), before);
        assert!(!interrupted(root));
        drop(playing);
        install(root, &state, SHORT).unwrap();
    }

    #[test]
    fn something_of_the_players_own_is_never_moved() {
        let folder = player("own");
        let root = &folder.0;
        write(&root.join("added/mine.txt"), "player");
        let before = files(root);
        assert!(install(root, &root.join(AREA).join("state"), SHORT).unwrap_err().contains("already is something named added"));
        assert_eq!(files(root), before);
    }

    #[test]
    fn a_strange_plan_is_refused() {
        let folder = player("plan");
        let good = r#"{"launcher":["1-a","1-b"],"old":["a"],"new":["a"]}"#;
        for (part, bad) in [("", ""), (good, ""), (good, "{}"), (r#""old":["a"],"new":["a"]"#, r#""old":[],"new":[]"#), (r#""old":["a"]"#, r#""old":["../x"]"#), (r#""new":["a"]"#, r#""new":["C:"]"#),
                            (r#""old":["a"]"#, r#""old":[".."]"#), (r#""old":["a"]"#, r#""old":["a\\b"]"#), (r#""new":["a"]"#, r#""new":[".update"]"#), (r#""new":["a"]"#, r#""new":["fagrishotlauncher.exe"]"#),
                            (r#""old":["a"]"#, r#""old":["a. "]"#), (r#""launcher":["1-a","1-b"],"#, ""), (r#""1-b""#, r#""""#)] {
            let text = if part.is_empty() { bad.to_owned() } else { good.replace(part, bad) };
            assert_ne!(text, good);
            write(&folder.0.join(AREA).join("plan.json"), &text);
            assert!(plan(&folder.0).is_none(), "{text}");
        }
        write(&folder.0.join(AREA).join("plan.json"), good);
        assert!(plan(&folder.0).is_some());
    }

    #[test]
    fn a_launcher_that_a_virus_scanner_removes_does_not_leave_a_mixture() {
        for stop in 0..9 {
            let folder = player(&format!("scanner{stop}"));
            let root = &folder.0;
            let before = files(root);
            STEPS.with(|left| left.set(Some(stop)));
            exchange(root, &plan(root).unwrap().pairs, Instant::now()).unwrap_err();
            STEPS.with(|left| left.set(None));
            fs::remove_file(root.join(AREA).join("new").join(LAUNCHER)).unwrap();
            assert!(matches!(recover_in(root, SHORT), Ok(Found::Undone)), "stopped after {stop} steps");
            assert_eq!(files(root), before, "stopped after {stop} steps");
        }
    }

    #[test]
    fn what_the_player_extracted_over_a_stopped_update_is_kept_beside() {
        let folder = player("over");
        let root = &folder.0;
        let before = files(root);
        STEPS.with(|left| left.set(Some(1)));       // docs has gone, and its successor has not come.
        exchange(root, &plan(root).unwrap().pairs, Instant::now()).unwrap_err();
        STEPS.with(|left| left.set(None));
        write(&root.join("docs/a.md"), "extracted again");
        assert!(matches!(recover_in(root, SHORT), Ok(Found::Undone)));
        let mut after = files(root);
        assert_eq!(after.remove("kept-from-update-1/docs/a.md").as_deref(), Some("extracted again"));
        assert_eq!(after, before);
        // Once the player has extracted a whole version by hand, the same one or a third one, nothing goes back.
        STEPS.with(|left| left.set(Some(3)));
        exchange(root, &plan(root).unwrap().pairs, Instant::now()).unwrap_err();
        STEPS.with(|left| left.set(None));
        for launcher in ["2", "3 by hand"] {
            assert!(interrupted(root));
            write(&root.join(LAUNCHER), launcher);
            assert!(matches!(recover_in(root, SHORT), Ok(Found::Nothing)));
            write(&root.join(LAUNCHER), "1");
        }
        // Nor when the new version has run already and only something of the old one is left.
        let told = fs::read_to_string(root.join(AREA).join("plan.json")).unwrap().replacen('{', r#"{"told":true,"#, 1);
        write(&root.join(AREA).join("plan.json"), &told);
        assert!(!interrupted(root));
    }

    #[test]
    fn a_launcher_that_is_write_protected_or_renamed_can_be_updated() {
        for renamed in [false, true] {
            let folder = player(if renamed { "renamed" } else { "protected" });
            let (root, launcher) = (&folder.0, folder.0.join(LAUNCHER));
            if renamed { fs::rename(&launcher, root.join("Game.exe")).unwrap(); } else {
                let mut rights = fs::metadata(&launcher).unwrap().permissions();
                rights.set_readonly(true);
                fs::set_permissions(&launcher, rights).unwrap();
            }
            install(root, &root.join(AREA).join("state"), SHORT).unwrap();
            assert_eq!(fs::read_to_string(&launcher).unwrap(), "2");
            assert!(!interrupted(root));
        }
    }

    #[cfg(windows)]
    #[test]
    fn a_helper_that_ends_without_a_word_is_noticed() {
        let folder = player("silent");
        let (root, area) = (&folder.0, folder.0.join(AREA));
        let before = files(root);
        // These programs of Windows end at once. The second one has something else in the file by then, as if it had been the helper.
        let system = PathBuf::from(std::env::var_os("SystemRoot").unwrap()).join("System32");
        fs::copy(system.join("where.exe"), area.join(HELPER)).unwrap();
        assert!(begin(root, "text").unwrap_err().starts_with("Windows did not start the update"));
        assert!(!exists(&area.join(REASON)));
        std::thread::scope(|s| {
            let window = s.spawn(|| begin(root, "text"));
            let until = Instant::now() + Duration::from_secs(5);
            while fs::remove_file(area.join(REASON)).is_err() && Instant::now() < until { std::thread::yield_now(); }
            window.join().unwrap().unwrap();
        });
        assert_eq!(files(root), before);
    }

    #[test]
    fn the_mark_is_the_one_of_python() {
        let folder = player("mark");
        write(&folder.0.join("x"), "123456789");
        assert_eq!(mark(&folder.0.join("x")), "9-cbf43926");      // The usual test value of CRC-32.
        assert_eq!(mark(&folder.0.join("none")), "");
    }

    #[test]
    fn two_programs_cannot_hold_the_lock() {
        let folder = player("lock");
        let area = folder.0.join(AREA);
        write(&area.join("old/x"), "");
        let first = lock(&area, EXCHANGE, SHORT).unwrap();
        assert!(lock(&area, EXCHANGE, SHORT).is_err());
        assert!(matches!(recover_in(&folder.0, SHORT), Ok(Found::Running)));
        drop(first);
        lock(&area, EXCHANGE, SHORT).unwrap();
    }
}
