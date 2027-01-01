"""Standalone GTK launcher. Command-line setup and play do not require GTK."""
import ctypes
import fcntl
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import setup
if os.environ.get('HELLBOY_APPIMAGE') == '1':
    sys.path.insert(1, str(HERE.parents[1]))
from setup import ROOT, GAME, ASSETS, local, backend, LOCK

PREFS = LOCK.parent / "linux.json"
SAVE = GAME / "hdd/hdd/Content/E000000000000001/4B4E07D3/00000001"


def launch(diagnostics=False, *, setup_if_needed=False):
    # The child keeps the setup/update lock even if the launcher is closed.
    local(LOCK.parent).mkdir(parents=True, exist_ok=True)
    with local(LOCK).open("ab") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ValueError("Hellboy or setup is already running.") from None
        if not setup.ready():
            if setup_if_needed:
                return None
            raise ValueError("Prepare game files first with the Hellboy launcher or --prepare.")
        env = os.environ.copy()
        if setup.read_json(PREFS).get("skip_intro") is True:
            env["XEX_SKIP_INTRO"] = "1"
        if diagnostics:
            env["XEX_DIAGNOSTICS"] = "1"
        return subprocess.Popen([GAME / "Hellboy"], cwd=GAME, env=env, pass_fds=(lock.fileno(),))


def save_prefs(values):
    local(PREFS.parent).mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=PREFS.parent) as tmp:
        path = Path(tmp) / PREFS.name
        path.write_text(json.dumps(values), encoding="utf-8")
        path.replace(local(PREFS))


def run(script, args, progress):
    cmd = [sys.executable, "-I", "-B", script, *args]
    last = ""
    with subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          encoding="utf-8", errors="replace") as process:
        for line in process.stdout:
            line = line.rstrip()
            prefix, _, rest = line.partition(" ")
            number, _, message = rest.partition(" ")
            if prefix == "PROGRESS" and number.isdigit():
                progress(int(number), message)
            elif line:
                last = line
                print(line, flush=True)
        if process.wait():
            raise ValueError(last or f"{script.name} exited with code {process.returncode}.")
    return last


def gamepad(window, pages, navigate, restore_cursor):
    """Use FAudio's bundled SDL2 for controllers only. GTK owns the window."""
    controllers = 0x2000  # SDL_INIT_GAMECONTROLLER
    try:
        sdl = ctypes.CDLL(str(GAME / "lib/libSDL2-2.0.so.0"))
        sdl.SDL_GameControllerOpen.restype = ctypes.c_void_p
        sdl.SDL_GameControllerGetButton.restype = ctypes.c_uint8
        sdl.SDL_GameControllerGetAxis.restype = ctypes.c_int16
        if sdl.SDL_InitSubSystem(controllers) != 0:
            return
    except (OSError, AttributeError):
        return
    sdl.SDL_GameControllerEventState(0)
    sdl.SDL_JoystickEventState(0)
    # SDL_CONTROLLER_BUTTON_A, B, DPAD_UP, DOWN, LEFT, RIGHT
    actions = ((0, Gdk.KEY_Return), (1, Gdk.KEY_Escape))
    directions = ((11, Gdk.KEY_Up), (12, Gdk.KEY_Down), (13, Gdk.KEY_Left), (14, Gdk.KEY_Right))
    pad, timer, previous = None, 0, None

    def read(buttons):
        return next((key for button, key in buttons if sdl.SDL_GameControllerGetButton(pad, button)), 0)

    def release():
        nonlocal pad
        if pad:
            sdl.SDL_GameControllerClose(pad)
            pad = None
            restore_cursor()

    def poll():
        nonlocal pad, timer, previous
        sdl.SDL_GameControllerUpdate()
        if pad and not sdl.SDL_GameControllerGetAttached(pad):
            release()
        if not pad:
            previous = None
            for index in range(sdl.SDL_NumJoysticks()):
                if sdl.SDL_IsGameController(index):
                    pad = ctypes.c_void_p(sdl.SDL_GameControllerOpen(index))
                    if pad:
                        break
        timer = GLib.timeout_add(25 if pad else 500, poll)
        if pad:
            action, direction = read(actions), read(directions)
            if not direction:
                x, y = (sdl.SDL_GameControllerGetAxis(pad, axis) for axis in (0, 1))
                if max(abs(x), abs(y)) > (10000 if previous and previous[1] else 18000):
                    if abs(y) >= abs(x):
                        direction = Gdk.KEY_Down if y > 0 else Gdk.KEY_Up
                    else:
                        direction = Gdk.KEY_Right if x > 0 else Gdk.KEY_Left
            # A/B work while steering. Releasing them must not repeat the held direction.
            old = previous
            previous = action, direction
            if old and action and not old[0]:
                navigate(action, True)
            elif old and not action and direction and not old[1]:
                navigate(direction, True)
        return False

    def stop(*_):
        nonlocal timer
        if timer:
            GLib.source_remove(timer)
            timer = 0
        release()

    def sync(*_):
        stop()
        if window.has_toplevel_focus() and pages.is_sensitive():
            poll()

    window.connect("notify::has-toplevel-focus", sync)
    pages.connect("notify::sensitive", sync)
    window.connect("destroy", stop)
    window.connect("destroy", lambda *_: sdl.SDL_QuitSubSystem(controllers))
    sync()


CSS = b"""
#panel {background: rgba(20,10,9,0.94); border: 1px solid #976849; padding: 22px 28px;}
.hb label {color: #ffebca; font: 16px sans-serif; text-shadow: 1px 2px 2px black;}
.hb label#heading {font: bold 20px serif; color: #f1c087;}
.hb label#edition {font: bold 14px sans-serif; color: #f7cd90; margin-bottom: 10px;}
.hb #status {background: #1d1110; padding: 9px 14px; font-size: 14px;}
.hb button {background: #321d18; border: 1px solid #a67750; border-radius: 4px;
            box-shadow:none; padding: 6px 14px; min-height: 25px;}
.hb button#choice {background: rgba(38,12,8,0.90); min-width: 260px;}
.hb button#choice label {font: bold 17px serif;}
.hb button:focus, .hb button:hover, .hb button#choice:focus, .hb button#choice:hover {
    background: #942117; border-color: #ffcd82; box-shadow: inset 0 0 0 1px #ffcd82;}
.hb checkbutton:focus label {color: #ffca67;}
.hb progressbar progress {background: #f8ba65;}
"""


def gui():
    global Gtk, Gdk, GLib
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk, Gdk, GLib, GdkPixbuf, Pango
    if not Gtk.init_check()[0]:
        raise ValueError("A Linux desktop is required for the launcher. Use --help for terminal setup.")
    css = Gtk.CssProvider()
    css.load_from_data(CSS)
    Gtk.StyleContext.add_provider_for_screen(Gdk.Screen.get_default(), css, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
    window = Gtk.Window(title="Hellboy: The Science of Evil   /   B.P.R.D. Edition")
    window.set_resizable(False)
    window.get_style_context().add_class("hb")
    window.set_icon_from_file(str(GAME / "linux/Hellboy.png"))
    image = GdkPixbuf.Pixbuf.new_from_file_at_scale(str(backend.HERE / "Cathedral.png"), 950, 592, False)
    backdrop = Gtk.Image()
    overlay = Gtk.Overlay()
    overlay.add(backdrop)
    window.add(overlay)
    pages = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10, halign=Gtk.Align.CENTER,
                    valign=Gtk.Align.CENTER, margin_bottom=28)
    overlay.add_overlay(pages)
    footer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, valign=Gtk.Align.END)
    bar = Gtk.ProgressBar()
    footer.add(bar)
    status = Gtk.Label(name="status", xalign=0, ellipsize=Pango.EllipsizeMode.END, max_width_chars=86)
    footer.add(status)
    overlay.add_overlay(footer)
    display = window.get_display()
    hand = GdkPixbuf.Pixbuf.new_from_file_at_scale(str(GAME / "linux/RightHand.cur"), 38, 38, True)
    pointer = Gdk.Cursor.new_from_pixbuf(display, hand, 2, 2)
    hidden = Gdk.Cursor.new_for_display(display, Gdk.CursorType.BLANK_CURSOR)

    def cursor(*_, controller=False):
        if window.get_window():
            window.get_window().set_cursor(hidden if controller else pointer)

    prefs = setup.read_json(PREFS)
    diagnostics = False
    ready = setup.ready()
    pending = None
    selected = {}
    controls = []
    busy = False
    cancel = None
    page = "home"
    tick = 0

    def animate():
        nonlocal tick
        if prefs.get("reduce_motion") or not window.is_active() or page != "home":
            if tick == 0:
                return True
            tick = 0
        else:
            tick += 1
        backdrop.set_from_pixbuf(image.new_subpixbuf(25 + int(23 * math.sin(tick / 140)), 0, 900, 592))
        return True

    def message(text, percent=0):
        status.set_text(text)
        status.set_tooltip_text(text)
        bar.set_fraction(min(100, max(0, percent)) / 100)

    def row():
        group = Gtk.Box(spacing=10, halign=Gtk.Align.CENTER)
        pages.add(group)
        return group

    def label(text, name="detail"):
        item = Gtk.Label(label=text, name=name, ellipsize=Pango.EllipsizeMode.MIDDLE, max_width_chars=70)
        item.set_tooltip_text(text)
        pages.add(item)

    def button(text, action, group=None, name="action"):
        item = Gtk.Button(label=text, name=name, halign=Gtk.Align.CENTER)
        item.connect("clicked", lambda *_: action())
        (group or pages).add(item)
        controls.append(item)
        return item

    def toggle(name, text, default=False):
        item = Gtk.CheckButton(label=text)
        item.set_active(diagnostics if name == "diagnostics" else prefs.get(name, default) is True)
        def changed(widget):
            nonlocal diagnostics
            if name == "diagnostics":
                diagnostics = widget.get_active()
                return
            values = dict(prefs, **{name: widget.get_active()})
            try:
                save_prefs(values)
                prefs.update(values)
            except backend.ERRORS as exc:
                widget.handler_block(handler)
                widget.set_active(not widget.get_active())
                widget.handler_unblock(handler)
                message(str(exc))
        handler = item.connect("toggled", changed)
        pages.add(item)
        controls.append(item)

    def open_folder(path):
        try:
            local(path).mkdir(parents=True, exist_ok=True)
            Gtk.show_uri_on_window(window, path.as_uri(), Gdk.CURRENT_TIME)
        except (OSError, ValueError, GLib.Error) as exc:
            message(str(exc))

    def perform(text, work, done):
        nonlocal busy
        busy = True
        pages.set_sensitive(False)
        message(text)

        def finish(result, failure):
            nonlocal busy, cancel
            busy = False
            cancel = None
            pages.set_sensitive(True)
            if failure:
                message(failure)
            else:
                done(result)

        def worker():
            def progress(percent, detail):
                GLib.idle_add(message, detail, percent)
            try:
                result = work(progress)
            except Exception as error:
                GLib.idle_add(finish, None, str(error) or type(error).__name__)
            else:
                GLib.idle_add(finish, result, None)
        threading.Thread(target=worker, daemon=True).start()

    def play():
        nonlocal diagnostics
        try:
            child = launch(diagnostics)
        except backend.ERRORS as exc:
            show("files", str(exc))
            return
        diagnostics = False
        if prefs.get("minimize", True):
            window.iconify()
        def returned(code):
            window.deiconify()
            window.present()
            show("home", f"Hellboy exited with code {code}. See game/logs." if code else "")
        perform("Hellboy running", lambda progress: child.wait(), returned)

    def open_release(url):
        try:
            Gtk.show_uri_on_window(window, url, Gdk.CURRENT_TIME)
        except GLib.Error as exc:
            message(f"{exc} Open this link manually: {url}")

    def change_location(reset=False):
        import appimage
        try:
            if reset:
                appimage.preference().unlink(missing_ok=True)
            elif not appimage.pick(window, Gtk):
                return
            env = os.environ.copy()
            env.pop("HELLBOY_DATA", None)
            entry = str(appimage.IMAGE / "AppRun")
            os.execve(entry, [entry], env)
        except backend.ERRORS as error:
            message(str(error))

    def install_folder():
        if not os.environ.get("HELLBOY_APPIMAGE"):
            return
        label(str(ROOT))
        if os.environ.get("HELLBOY_LOCATION_LOCKED") != "1":
            group = row()
            button("Install folder", change_location, group)
            button("Reset to default", lambda: change_location(True), group)

    def update():
        nonlocal pending
        if pending and pending.startswith("https://"):
            open_release(pending)
            return
        if pending:
            script, args, title = "install_update.py", ["--install", pending], "Downloading update"
        else:
            script, args, title = "check_updates.py", [], "Checking GitHub and GitLab"
        def complete(reply):
            nonlocal pending
            if reply == "restart" and pending:
                starter = str(ROOT / "Hellboy.sh")
                try:
                    os.execv(starter, [starter])
                except OSError as exc:
                    message(f"Update installed. Restart Hellboy.sh manually. {exc}")
                return
            if os.environ.get("HELLBOY_APPIMAGE") == "1":
                note, marker, url = reply.rpartition(" manually from ")
                if marker and url.startswith(("https://github.com/", "https://gitlab.com/")):
                    pending = url
                    show("settings", note + " from the release page. Verify it and replace the AppImage.")
                else:
                    show("settings", reply)
                return
            fields = reply.split("|", 2)
            pending = fields[1] if reply.startswith("update|") else None
            note = fields[2] + " " if len(fields) == 3 else ""
            show("settings", f"{note}{pending} available. Install update to download and restart." if pending else reply)
        perform(title, lambda progress: run(backend.HERE / script, args, progress), complete)

    def choose(role, folder=False):
        action = Gtk.FileChooserAction.SELECT_FOLDER if folder else Gtk.FileChooserAction.OPEN
        dialog = Gtk.FileChooserDialog(title="Choose game folder" if folder else "Choose file",
                                       transient_for=window, action=action)
        dialog.add_buttons("Cancel", Gtk.ResponseType.CANCEL, "Choose", Gtk.ResponseType.OK)
        dialog.set_current_folder(str(ASSETS))
        if dialog.run() == Gtk.ResponseType.OK:
            selected[role] = dialog.get_filename()
            scan([role])
        dialog.destroy()

    verified = {}
    def scan(roles):
        for role in roles:
            verified.pop(role, None)
        def detect(progress):
            with backend.exclusive():
                return {role: backend.detect(role, selected.get(role), backend.manifest() if role == "game" else {},
                                             progress) for role in roles}
        def done(results):
            verified.update(results)
            show(page, "  •  ".join(note for path, note in results.values()))
        perform("Checking sources in assets", detect, done)

    def action(kind, role="game"):
        nonlocal cancel
        source = verified.get(role, (None,))[0]
        args = ["--" + kind]
        if kind in ("install-dlc", "repair-dlc", "prepare", "repair"):
            if not source:
                scan([role])
                return
            args += ["--" + role, str(source)]
        if kind == "verify-dlc":
            args += ["--" + role, "installed"]
        cancelled = threading.Event()
        cancel = cancelled.set
        def execute(progress):
            with tempfile.TemporaryDirectory() as tmp:
                marker = Path(tmp) / "cancel"
                def advance(percent, detail):
                    if cancelled.is_set():
                        marker.touch()
                    progress(percent, detail + "   •   Esc to cancel" if percent < 100 else detail)
                run(HERE / "setup.py", [*args, "--cancel-file", marker], advance)
                return setup.ready()
        def done(state):
            nonlocal ready
            ready = state
            selected.pop(role, None)
            installed = ASSETS if role == "game" else ASSETS / backend.pack_path(role)
            verified[role] = (installed, "Verified")
            show(page, "Game ready" if role == "game" else backend.PACKS[role][0] + " verified")
        perform("Checking files", execute, done)


    def show(target, info="", refresh=False):
        nonlocal page, pending
        page = target
        pending = pending if page == "settings" else None
        controls.clear()
        for child in pages.get_children():
            pages.remove(child)
        pages.set_name("home" if page == "home" else "panel")
        if page == "home":
            lettering = Gtk.Image.new_from_file(str(HERE / "Title.png"))
            lettering.get_accessible().set_name("Hellboy")
            pages.add(lettering)
            label("T H E   S C I E N C E   O F   E V I L", "heading")
            label("B . P . R . D .   E D I T I O N", "edition")
            button("Play" if ready else "Install", play if ready else lambda: show("files", refresh=True), name="choice")
            button("Game files", lambda: show("files", refresh=not ready), name="choice")
            button("DLC", lambda: show("dlc", refresh=True), name="choice")
            button("Settings", lambda: show("settings"), name="choice")
            button("Quit", window.close, name="choice")
            info = info or ("Ready to play" if ready else "Choose Install to verify your disc and prepare Hellboy.")
        elif page == "settings":
            label("LAUNCHER SETTINGS", "heading")
            install_folder()
            toggle("reduce_motion", "Reduce motion")
            toggle("minimize", "Minimize on play", True)
            toggle("skip_intro", "Skip intro")
            toggle("diagnostics", "Diagnostics for the next game")
            group = row()
            button("Saves", lambda: open_folder(SAVE), group)
            button("Logs", lambda: open_folder(GAME / "logs"), group)
            button("Open folder", lambda: open_folder(ROOT), group)
            if os.environ.get("RECOMPLAUNCHER") != "1":
                action_name = "Open release page" if pending and pending.startswith("https://") else "Install update"
                button(action_name if pending else "Check for updates", update)
            info = info or "Change controls, video and audio in the game’s Options menu."
        elif page == "files":
            label("GAME FILES", "heading")
            install_folder()
            source = verified.get("game", (None,))[0]
            label(str(source or (ASSETS if ready else "Choose the Hellboy ISO or a complete extracted disc folder.")))
            group = row()
            button("Choose ISO", lambda: choose("game"), group)
            button("Choose folder", lambda: choose("game", True), group)
            button("Refresh", lambda: scan(["game"]), group)
            group = row()
            if ready:
                button("Play", play, group)
            if source:
                button("Prepare game" if (ASSETS / "default.xex").exists() else "Install",
                       lambda: action("prepare"), group)
                if (ASSETS / "default.xex").exists() and source != ASSETS:
                    button("Repair", lambda: action("repair"), group)
            if (ASSETS / "default.xex").is_file():
                button("Verify files", lambda: action("verify"), group)
                button("Build shaders", lambda: action("shaders"), group)
            info = info or "Choose a source or put the ISO in assets and select Refresh."
        elif page == "dlc":
            label("OPTIONAL DLC", "heading")
            for role, (name, *_) in backend.PACKS.items():
                path = ASSETS / backend.pack_path(role)
                source, note = verified.get(role, (None, ""))
                label(name + ("   •   " + note if note else ""))
                group = row()
                button("Choose file", lambda r=role: choose(r), group)
                if source == path or (not source and path.is_file()):
                    button("Verify", lambda r=role: action("verify-dlc", r), group)
                elif source:
                    repair = path.exists()
                    button("Repair" if repair else "Install",
                           lambda r=role, fix=repair: action("repair-dlc" if fix else "install-dlc", r), group)
            group = row()
            button("Open assets folder", lambda: open_folder(ASSETS), group)
            button("Refresh", lambda: scan(backend.PACKS), group)
            info = info or "Place your ZIP or LIVE packages in assets, then select Refresh."
        if page != "home":
            button("Back", lambda: show("home"))
        message(info)
        pages.show_all()
        controls[0].grab_focus()
        if refresh:
            scan(["game"] if page == "files" else backend.PACKS)

    def navigate(key, controller=False):
        if busy:
            if key == Gdk.KEY_Escape and cancel:
                cancel()
                message("Cancelling after the current step…")
            return True
        if controller:
            cursor(controller=True)
        focus = window.get_focus()
        if key == Gdk.KEY_Escape:
            if page != "home":
                show("home")
            else:
                window.close()
        elif key in (Gdk.KEY_Return, Gdk.KEY_KP_Enter) and focus in controls:
            focus.clicked()
        elif key in (Gdk.KEY_Up, Gdk.KEY_Down, Gdk.KEY_Left, Gdk.KEY_Right):
            step = 1 if key in (Gdk.KEY_Down, Gdk.KEY_Right) else -1
            i = controls.index(focus) if focus in controls else 0
            controls[(i + step) % len(controls)].grab_focus()
        else:
            return False
        return True

    window.add_events(Gdk.EventMask.POINTER_MOTION_MASK)
    window.connect("motion-notify-event", cursor)
    window.connect("key-press-event", lambda w, e: navigate(e.keyval))
    window.connect("delete-event", lambda *_: busy)
    window.connect("destroy", Gtk.main_quit)
    backdrop.set_from_pixbuf(image.new_subpixbuf(25, 0, 900, 592))
    show("home")
    window.show_all()
    cursor()
    gamepad(window, pages, navigate, cursor)
    timer = GLib.timeout_add(55, animate)
    Gtk.main()
    GLib.source_remove(timer)
    return 0


def main(argv):
    try:
        if not argv:
            return gui()
        if argv in (["--play"], ["--play", "--setup-if-needed"]):
            child = launch(setup_if_needed="--setup-if-needed" in argv)
            return gui() if child is None else child.wait()
        if argv == ["--check-updates"]:
            return subprocess.call([sys.executable, "-I", "-B", backend.HERE / "check_updates.py"])
        if argv in (["-h"], ["--help"]):
            print("Run Hellboy without arguments to open the launcher, --play to play, or --check-updates to check GitHub and GitLab.")
        return setup.main(argv)
    except ImportError as exc:
        print(f"Install Python 3 with PyGObject and GTK 3 or use --help. {exc}", file=sys.stderr)
    except backend.ERRORS as exc:
        print(str(exc), file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
