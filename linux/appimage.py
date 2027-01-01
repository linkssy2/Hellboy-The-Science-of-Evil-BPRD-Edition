"""Start Hellboy with one persistent, writable data root outside the AppImage."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import uuid

IMAGE = Path(__file__).resolve().parent
PAYLOAD = IMAGE / "support/payload"
sys.path.insert(0, str(PAYLOAD))
sys.path.insert(1, str(PAYLOAD / "tools"))
from extract_xdvdfs import publish_noreplace

TITLE = "Hellboy-BPRD"
MARKER = ".hellboy-install"
MISSING = "The selected Hellboy drive is missing or has changed. Reconnect it or choose another folder."


def xdg(variable, fallback):
    value = Path(os.environ.get(variable, ""))
    return value if value.is_absolute() else Path.home() / fallback


def preference():
    return xdg("XDG_CONFIG_HOME", ".config") / TITLE / "install.json"


def absolute(path):
    if not path.is_absolute() or path.resolve() != path or path == path.parent or path.is_relative_to(IMAGE):
        raise ValueError(f"Choose a writable absolute Hellboy folder outside the application. Check {path}")
    return path


def target():
    for key in ("RECOMPLAUNCHER_DATA", "HELLBOY_DATA"):
        if os.environ.get(key):
            return absolute(Path(os.environ[key]))
    if preference().exists():
        saved = json.loads(preference().read_bytes())
        if not isinstance(saved, dict) or not isinstance(saved.get("path"), str) or not saved.get("id"):
            raise ValueError("Invalid install location. Choose another folder or reset it.")
        path = absolute(Path(saved["path"]))
        marker = path / MARKER
        if marker.is_symlink() or not marker.is_file() or marker.read_text() != saved["id"]:
            raise ValueError(MISSING)
        return path
    return absolute(xdg("XDG_DATA_HOME", ".local/share") / TITLE)


def probe(path):
    with TemporaryDirectory(dir=path, prefix=".hellboy-probe-") as tmp:
        script = Path(tmp) / "new"
        ready = Path(tmp) / "ready"
        script.write_bytes(b"#!/bin/sh\nexit 0\n")
        script.chmod(0o700)
        publish_noreplace(script, ready)
        try:
            subprocess.run([ready], check=True, timeout=5)
        except (OSError, subprocess.SubprocessError) as exc:
            raise ValueError("Choose a writable Linux drive that allows program execution.") from exc


def choose(path):
    absolute(path).mkdir(parents=True, exist_ok=True)
    probe(path)
    marker = absolute(path / MARKER)
    if not marker.exists():
        with marker.open("x") as file:
            file.write(uuid.uuid4().hex)
    identity = marker.read_text()
    if len(identity) != 32 or any(c not in "0123456789abcdef" for c in identity):
        raise ValueError("Invalid Hellboy install marker. Select a different folder.")
    config = preference()
    config.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=config.parent) as tmp:
        new = Path(tmp) / config.name
        new.write_text(json.dumps({"path": str(path), "id": identity}))
        new.replace(config)


def pick(parent, Gtk):
    dialog = Gtk.FileChooserDialog(title="Install folder", transient_for=parent,
                                   action=Gtk.FileChooserAction.SELECT_FOLDER)
    dialog.add_buttons("Cancel", Gtk.ResponseType.CANCEL, "Choose", Gtk.ResponseType.OK)
    try:
        if dialog.run() != Gtk.ResponseType.OK:
            return False
        folder = Path(dialog.get_filename())
    finally:
        dialog.destroy()
    location = folder if folder.name == TITLE or (folder / MARKER).is_file() else folder / TITLE
    free = shutil.disk_usage(folder).free / 2**30
    confirm = Gtk.MessageDialog(transient_for=parent, modal=True, text="Use this install folder?")
    confirm.format_secondary_text(f"{location}\n{free:.1f} GiB free. Allow 8 GiB for setup.\n"
                                  "Existing files stay where they are. Hellboy will restart.")
    confirm.add_buttons("Cancel", Gtk.ResponseType.CANCEL, "Use folder", Gtk.ResponseType.OK)
    try:
        if confirm.run() != Gtk.ResponseType.OK:
            return False
        choose(location)
        return True
    finally:
        confirm.destroy()


def recover(error):
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk
    if not Gtk.init_check()[0]:
        raise error
    dialog = Gtk.MessageDialog(text="Hellboy install folder unavailable", modal=True)
    dialog.format_secondary_text(str(error))
    dialog.add_buttons("Quit", Gtk.ResponseType.CANCEL, "Install folder", 1,
                       "Reset to default", 2, "Retry", 3)
    try:
        response = dialog.run()
        if response == 1:
            return pick(dialog, Gtk)
        if response == 2:
            preference().unlink(missing_ok=True)
        return response in (2, 3)
    finally:
        dialog.destroy()


def sync(root):
    # The native host locates its disc and writable game state relative to its executable.
    import install_update as updater
    import setup_backend as setup
    if setup.ROOT != root:
        raise ValueError("The Linux installer selected the wrong data folder.")
    with setup.exclusive():
        inventory, _ = updater.inventory(IMAGE)
        files = {name: digest for name, digest in inventory.items() if name.startswith("game/")}
        for name in ("build_guest.py", "shader_setup.py", "files.sha256"):
            key = updater.PAYLOAD + name
            files[key] = inventory[key]
        record = setup.local(setup.lock_path().parent / "runtime.json")
        old = json.loads(record.read_bytes()) if record.is_file() else {}
        if not isinstance(old, dict):
            raise ValueError(f"Check the previous runtime inventory at {record}.")
        setup.local(root / "assets").mkdir(exist_ok=True)
        with TemporaryDirectory(dir=root, prefix=".hellboy-runtime-") as tmp:
            work = Path(tmp)
            changes = []
            for name, wanted in files.items():
                if not name.startswith("game/"):
                    if updater.digest(updater.local(IMAGE, name)) != wanted:
                        raise ValueError(f"Damaged AppImage payload at {name}. Download it again.")
                    continue
                target_file = updater.local(root, name)
                current = updater.digest(target_file)
                executable = name in updater.PROGRAMS
                if current == wanted and (not executable or os.access(target_file, os.X_OK)):
                    continue
                if current not in (None, wanted, old.get(name)):
                    raise ValueError(f"Preserving local changes. Move {target_file} aside before retrying.")
                staged = work / name
                staged.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(updater.local(IMAGE, name), staged)
                if updater.digest(staged) != wanted:
                    raise ValueError(f"Damaged AppImage payload at {name}. Download it again.")
                staged.chmod(0o755 if executable else 0o644)
                changes.append((staged, target_file, current))
            if changes or files != old:
                probe(root)
                setup.local(root / "assets" / setup.READY).unlink(missing_ok=True)
                for staged, destination, current in changes:
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    if current is None:
                        publish_noreplace(staged, destination)
                    elif updater.digest(destination) == current:
                        staged.replace(destination)
                    else:
                        raise ValueError(f"Local file changed during installation. Check {destination}.")
            if files != old:
                new = work / "runtime.json"
                new.write_text(json.dumps(files, sort_keys=True))
                new.replace(record)


def main(args):
    if args[:1] in (["prepare"], ["launch"]):
        os.environ["RECOMPLAUNCHER"] = "1"
    if os.environ.get("RECOMPLAUNCHER_DATA"):
        os.environ["RECOMPLAUNCHER"] = "1"
    if os.environ.get("RECOMPLAUNCHER") == "1" and not os.environ.get("RECOMPLAUNCHER_DATA"):
        raise ValueError("RecompLauncher must supply RECOMPLAUNCHER_DATA.")
    override = bool(os.environ.get("HELLBOY_DATA") or os.environ.get("RECOMPLAUNCHER_DATA"))
    while True:
        try:
            root = target()
            break
        except (ValueError, OSError) as error:
            if args or override:
                raise
            if not recover(error):
                return 1
    os.environ.update(HELLBOY_APPIMAGE="1", HELLBOY_DATA=str(root), APPDIR=str(IMAGE),
                      HELLBOY_LOCATION_LOCKED="1" if override else "0")
    root.mkdir(parents=True, exist_ok=True)
    sync(root)
    if args[:1] in (["prepare"], ["launch"]):
        helper = PAYLOAD / "recomplauncher.sh"
        os.execv(helper, [str(helper), *args])
    os.execv(sys.executable, [sys.executable, "-I", "-B", str(PAYLOAD / "frontend.py"), *args])


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (ImportError, OSError, ValueError, RuntimeError) as exc:
        print(f"Hellboy: {exc}", file=sys.stderr)
        sys.exit(1)
