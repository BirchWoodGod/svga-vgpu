"""GTK4 + libadwaita front end. Minimal v0: list VMs, create one from an ISO, play, shut down,
host check, and the anti-cheat notice on first run. All the work happens in vm.py."""
import os
import sys
import threading

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, Gio, GLib, Gtk  # noqa: E402

from . import __version__, config, host, vm  # noqa: E402
from .config import ConfigError, VMConfig  # noqa: E402
from .paths import APP_ID, find_host  # noqa: E402

ANTICHEAT_BODY = (
    "Many online games with kernel-level anti-cheat refuse to run in any virtual machine: "
    "Valorant and League of Legends (Vanguard), Fortnite and many Easy Anti-Cheat games, "
    "Battlefield 6 and other EA games, Call of Duty, FACEIT, Rainbow Six, Destiny 2, and "
    "possibly GTA Online (BattlEye). It is decided per game and can change with any update.\n\n"
    "This app never hides that Windows runs in a virtual machine. Hiding it is anti-cheat evasion "
    "and can get your game account banned. If a game refuses the VM, that's the answer.\n\n"
    "Good fits: single-player and offline games, and online games without kernel anti-cheat "
    "(CS2 on Valve servers, Minecraft, ...), using Direct3D 9 to 11. Direct3D 12, and Vulkan or "
    "OpenGL inside Windows, don't work yet.\n\n"
    "You need your own Windows 11 ISO and licence. Windows works unactivated, with a watermark."
)


def run_bg(fn, done):
    """fn() in a thread; done(result, error) back on the GTK main loop."""
    def work():
        try:
            r, e = fn(), None
        except Exception as ex:  # noqa: BLE001 (shown to the user)
            r, e = None, ex
        GLib.idle_add(lambda: (done(r, e), False)[1])
    threading.Thread(target=work, daemon=True).start()


class CreateDialog(Adw.Dialog):
    def __init__(self, win):
        super().__init__(title="New Windows VM", content_width=560, content_height=720)
        self.win = win
        self.iso = None
        self.tools = None
        tv = Adw.ToolbarView()
        hb = Adw.HeaderBar()
        self.create_btn = Gtk.Button(label="Create and Install", css_classes=["suggested-action"])
        self.create_btn.connect("clicked", self.on_create)
        hb.pack_end(self.create_btn)
        tv.add_top_bar(hb)
        page = Adw.PreferencesPage()
        tv.set_content(page)
        self.set_child(tv)

        g = Adw.PreferencesGroup(title="Windows",
                                 description="Download the Windows 11 ISO from microsoft.com/software-download/windows11.")
        page.add(g)
        self.name = Adw.EntryRow(title="Name", text=self._free_name())
        g.add(self.name)
        self.iso_row = Adw.ActionRow(title="Windows 11 ISO", subtitle="Not chosen")
        b = Gtk.Button(label="Choose…", valign=Gtk.Align.CENTER)
        b.connect("clicked", lambda *_: self.pick("iso"))
        self.iso_row.add_suffix(b)
        g.add(self.iso_row)
        self.edition = Adw.ComboRow(title="Edition", model=Gtk.StringList.new(["Pro", "Home"]))
        g.add(self.edition)
        self.key = Adw.EntryRow(title="Product key (optional, activate later otherwise)")
        g.add(self.key)

        g = Adw.PreferencesGroup(title="Your Windows account")
        page.add(g)
        self.user = Adw.EntryRow(title="User name", text="Player")
        g.add(self.user)
        self.pw = Adw.PasswordEntryRow(title="Password (optional)")
        g.add(self.pw)
        self.autologon = Adw.SwitchRow(title="Sign in automatically", active=True)
        g.add(self.autologon)

        g = Adw.PreferencesGroup(title="Hardware")
        page.add(g)
        mem = max(4, int(host.meminfo_gib() * 0.75))
        self.disk = Adw.SpinRow.new_with_range(64, 2048, 8)
        self.disk.set_title("Disk (GB)")
        self.disk.set_subtitle("Only uses space as Windows fills it")
        self.disk.set_value(120)
        self.ram = Adw.SpinRow.new_with_range(4, mem, 1)
        self.ram.set_title("Memory (GB)")
        self.ram.set_value(min(8, mem))
        ncpu = os.cpu_count() or 4
        self.cpus = Adw.SpinRow.new_with_range(2, ncpu, 1)
        self.cpus.set_title("CPU cores")
        self.cpus.set_value(min(max(2, ncpu // 2), 8))
        self.net = Adw.SwitchRow(title="Internet", subtitle="Turned on after Windows is installed", active=True)
        for r in (self.disk, self.ram, self.cpus, self.net):
            g.add(r)

        g = Adw.PreferencesGroup(title="3D graphics driver",
                                 description=vm.VMWARE_NOTICE)
        page.add(g)
        self.tools_row = Adw.ActionRow(title="VMware Tools ISO (optional)", subtitle="Not chosen: basic graphics only")
        b = Gtk.Button(label="Choose…", valign=Gtk.Align.CENTER)
        b.connect("clicked", lambda *_: self.pick("tools"))
        self.tools_row.add_suffix(b)
        g.add(self.tools_row)
        self.accept = Adw.SwitchRow(title="I checked VMware's licence terms and may use it here", sensitive=False)
        g.add(self.accept)
        self.d3d11 = Adw.SwitchRow(title="Direct3D 11 (experimental)",
                                   subtitle="Needed by most D3D11 games; can misrender some formats")
        g.add(self.d3d11)

    def _free_name(self):
        names = set(config.list_names())
        n, i = "Windows-11", 2
        while n in names:
            n, i = f"Windows-11-{i}", i + 1
        return n

    def pick(self, which):
        d = Gtk.FileDialog(title="Choose an ISO")
        f = Gtk.FileFilter()
        f.set_name("Disc images (*.iso)")
        f.add_pattern("*.iso")
        f.add_pattern("*.ISO")
        filters = Gio.ListStore.new(Gtk.FileFilter)
        filters.append(f)
        d.set_filters(filters)

        def done(dlg, res):
            try:
                path = dlg.open_finish(res).get_path()
            except GLib.Error:
                return
            if which == "iso":
                self.iso = path
                self.iso_row.set_subtitle(path)
            else:
                self.tools = path
                self.tools_row.set_subtitle(path)
                self.accept.set_sensitive(True)
        d.open(self.win, None, done)

    def on_create(self, *_):
        c = VMConfig(name=self.name.get_text().strip(), windows_iso=self.iso or "",
                     edition=self.edition.get_selected_item().get_string(),
                     product_key=self.key.get_text().strip().upper(), username=self.user.get_text().strip(),
                     password=self.pw.get_text(), autologon=self.autologon.get_active(),
                     disk_gib=int(self.disk.get_value()), ram_gib=int(self.ram.get_value()),
                     cpus=int(self.cpus.get_value()), net="user" if self.net.get_active() else "none",
                     d3d11=self.d3d11.get_active())
        try:
            c.validate()
        except ConfigError as e:
            self.win.toast(str(e))
            return
        self.create_btn.set_sensitive(False)
        self.create_btn.set_label("Creating…")
        tools, accept = self.tools, self.accept.get_active()

        def work():
            vm.create(c, tools_iso=tools, accept_vmware_terms=accept)
            vm.start(c.name)
            return c.name

        def done(name, err):
            if err:
                self.create_btn.set_sensitive(True)
                self.create_btn.set_label("Create and Install")
                self.win.error("Couldn't create the VM", str(err))
                return
            self.close()
            self.win.toast(f"Installing Windows in {name}: about 20–30 minutes, no clicks needed")
            self.win.refresh()
        run_bg(work, done)


class HostDialog(Adw.Dialog):
    def __init__(self):
        super().__init__(title="This computer", content_width=600, content_height=640)
        tv = Adw.ToolbarView()
        tv.add_top_bar(Adw.HeaderBar())
        page = Adw.PreferencesPage()
        tv.set_content(page)
        self.set_child(tv)
        checks = host.check_all(find_host())
        g = Adw.PreferencesGroup(
            title="Ready to play" if host.ready(checks) else "Some things need fixing",
            description="Fixes marked 'needs administrator' are one command you run yourself; "
                        "the app never asks for root by itself.")
        page.add(g)
        for c in checks:
            row = Adw.ActionRow(title=GLib.markup_escape_text(c.title),
                                subtitle=GLib.markup_escape_text(c.detail), subtitle_selectable=True)
            icon = "emblem-ok-symbolic" if c.ok else ("dialog-error-symbolic" if c.required else "dialog-warning-symbolic")
            row.add_prefix(Gtk.Image.new_from_icon_name(icon))
            if not c.ok and c.fix:
                exp = Adw.ExpanderRow(title=row.get_title(), subtitle=row.get_subtitle())
                exp.add_prefix(Gtk.Image.new_from_icon_name(icon))
                fix = Gtk.Label(label=("Needs administrator: " if c.root else "") + c.fix, selectable=True,
                                wrap=True, xalign=0, margin_top=8, margin_bottom=8, margin_start=12, margin_end=12)
                exp.add_row(fix)
                g.add(exp)
            else:
                g.add(row)


class Window(Adw.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="Gaming VM", default_width=760, default_height=560)
        self.toasts = Adw.ToastOverlay()
        tv = Adw.ToolbarView()
        hb = Adw.HeaderBar()
        add = Gtk.Button(icon_name="list-add-symbolic", tooltip_text="New Windows VM")
        add.connect("clicked", lambda *_: CreateDialog(self).present(self))
        hb.pack_start(add)
        menu = Gio.Menu()
        menu.append("This Computer…", "app.host")
        menu.append("Which Games Work…", "app.games")
        menu.append("About", "app.about")
        hb.pack_end(Gtk.MenuButton(icon_name="open-menu-symbolic", menu_model=menu))
        tv.add_top_bar(hb)
        self.stack = Gtk.Stack()
        self.empty = Adw.StatusPage(icon_name="computer-symbolic", title="No Windows VM yet",
                                    description="Bring a Windows 11 ISO; the app installs Windows for you.")
        b = Gtk.Button(label="Create a Windows VM", halign=Gtk.Align.CENTER, css_classes=["pill", "suggested-action"])
        b.connect("clicked", lambda *_: CreateDialog(self).present(self))
        self.empty.set_child(b)
        self.stack.add_named(self.empty, "empty")
        self.page = Adw.PreferencesPage()
        self.group = None
        self.stack.add_named(self.page, "list")
        tv.set_content(self.stack)
        self.toasts.set_child(tv)
        self.set_content(self.toasts)
        self.rows = {}
        self.busy = set()
        self.host = find_host()
        self.refresh()
        GLib.timeout_add_seconds(2, lambda: (self.refresh(), True)[1])

    def toast(self, text):
        self.toasts.add_toast(Adw.Toast(title=GLib.markup_escape_text(text), timeout=6))

    def error(self, heading, body):
        d = Adw.AlertDialog(heading=heading, body=body)
        d.add_response("ok", "OK")
        d.present(self)

    def refresh(self):
        names = config.list_names()
        self.stack.set_visible_child_name("list" if names else "empty")
        if set(names) != set(self.rows):
            if self.group:
                self.page.remove(self.group)
            self.group = Adw.PreferencesGroup(title="Your VMs")
            self.page.add(self.group)
            self.rows = {}
            for n in names:
                row = Adw.ActionRow(title=GLib.markup_escape_text(n))
                btn = Gtk.Button(valign=Gtk.Align.CENTER)
                btn.connect("clicked", self.on_button, n)
                row.add_suffix(btn)
                self.group.add(row)
                self.rows[n] = (row, btn)
        for n, (row, btn) in self.rows.items():
            try:
                c = config.load(n)
                s = vm.status(n, self.host)
            except (ConfigError, ValueError, OSError) as e:
                row.set_subtitle(GLib.markup_escape_text(f"Broken: {e}"))
                btn.set_visible(False)
                continue
            label = "Working…" if n in self.busy else s.label
            row.set_subtitle(f"{label} · {c.ram_gib} GB memory · {c.cpus} cores · {c.disk_gib} GB disk"
                             + (" · D3D11" if c.d3d11 else "") + ("" if c.driver or s.state == "installed" else " · basic graphics"))
            btn.set_visible(True)
            btn.set_sensitive(n not in self.busy)
            if s.running:
                btn.set_label("Shut Down")
                btn.set_css_classes([])
            else:
                btn.set_label("Install Windows" if s.state != "installed" else "Play")
                btn.set_css_classes(["suggested-action"])

    def on_button(self, btn, name):
        try:
            running = vm.status(name, self.host).running
        except (ConfigError, OSError) as e:
            self.error("Error", str(e))
            return
        self.busy.add(name)
        self.refresh()

        def done(_r, err):
            self.busy.discard(name)
            if err:
                self.error(f"{name}: shut down failed" if running else f"{name}: couldn't start", str(err))
            self.refresh()
        if running:
            self.toast(f"Shutting down Windows in {name}…")
            run_bg(lambda: vm.stop(name, timeout=180), done)
        else:
            run_bg(lambda: vm.start(name), done)


class App(Adw.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID, flags=Gio.ApplicationFlags.DEFAULT_FLAGS)
        for name, fn in (("host", self.on_host), ("games", self.on_games), ("about", self.on_about)):
            a = Gio.SimpleAction.new(name, None)
            a.connect("activate", fn)
            self.add_action(a)

    def do_activate(self):
        w = self.props.active_window or Window(self)
        w.present()
        if not config.load_settings().get("anticheat_seen"):
            self.on_games(first=True)

    def on_host(self, *_):
        HostDialog().present(self.props.active_window)

    def on_games(self, *_, first=False):
        d = Adw.AlertDialog(heading="Which games can work", body=ANTICHEAT_BODY)
        d.add_response("ok", "I Understand" if first else "OK")

        def seen(*_):
            s = config.load_settings()
            s["anticheat_seen"] = True
            config.save_settings(s)
        d.connect("response", seen)
        d.present(self.props.active_window)

    def on_about(self, *_):
        Adw.AboutDialog(application_name="Gaming VM", application_icon="computer-symbolic",
                        version=__version__, developer_name="svga-vgpu",
                        website="https://github.com/BirchWoodGod/svga-vgpu",
                        comments="Windows 11 with 3D graphics in a virtual machine, on any Linux distro.",
                        license_type=Gtk.License.MIT_X11).present(self.props.active_window)


def main():
    return App().run(sys.argv)


if __name__ == "__main__":
    sys.exit(main())
