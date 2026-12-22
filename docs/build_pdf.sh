#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HTML="$SCRIPT_DIR/report.html"
PDF="$SCRIPT_DIR/report.pdf"

if python3 -c 'import gi; gi.require_version("Gtk","3.0"); gi.require_version("WebKit2","4.1")' >/dev/null 2>&1; then
	export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
	if [[ -z "${WAYLAND_DISPLAY:-}" && -S "$XDG_RUNTIME_DIR/wayland-0" ]]; then
		export WAYLAND_DISPLAY="wayland-0"
	fi
	if [[ -z "${WAYLAND_DISPLAY:-}" && -z "${DISPLAY:-}" && -S /tmp/.X11-unix/X0 ]]; then
		export DISPLAY=":0"
	fi
	export WEBKIT_DISABLE_DMABUF_RENDERER=1
	export WEBKIT_DISABLE_COMPOSITING_MODE=1

	python3 - "$HTML" "$PDF" <<'EOF'
import os, sys, gi
gi.require_version("Gtk", "3.0")
gi.require_version("WebKit2", "4.1")
from gi.repository import Gtk, WebKit2, GLib

html_path = os.path.abspath(sys.argv[1])
pdf_path = os.path.abspath(sys.argv[2])

web = WebKit2.WebView()
win = Gtk.OffscreenWindow()
win.set_default_size(900, 1200)
win.add(web)
win.show_all()

def on_finished(_op):
    Gtk.main_quit()

def on_failed(_op, err):
    print("ERROR: print failed:", err, file=sys.stderr)
    sys.exit(1)

def start_print(view):
    settings = Gtk.PrintSettings()
    settings.set_printer("Print to File")
    settings.set(Gtk.PRINT_SETTINGS_OUTPUT_FILE_FORMAT, "pdf")
    settings.set(Gtk.PRINT_SETTINGS_OUTPUT_URI, "file://" + pdf_path)
    paper = Gtk.PaperSize.new(Gtk.PAPER_NAME_A4)
    setup = Gtk.PageSetup()
    setup.set_paper_size(paper)
    setup.set_top_margin(18, Gtk.Unit.MM)
    setup.set_bottom_margin(18, Gtk.Unit.MM)
    setup.set_left_margin(16, Gtk.Unit.MM)
    setup.set_right_margin(16, Gtk.Unit.MM)
    op = WebKit2.PrintOperation.new(view)
    op.set_print_settings(settings)
    op.set_page_setup(setup)
    op.connect("finished", on_finished)
    op.connect("failed", on_failed)
    op.print_()
    return False

def on_load(view, event):
    if event == WebKit2.LoadEvent.FINISHED:
        GLib.timeout_add(400, start_print, view)

web.connect("load-changed", on_load)
web.load_uri("file://" + html_path)
GLib.timeout_add_seconds(20, lambda: (print("ERROR: timeout", file=sys.stderr), sys.exit(2)))
Gtk.main()
EOF
	echo "Generated: $PDF"
else
	echo "ERROR: WebKit2GTK not found; open docs/report.html in a browser and print to PDF." >&2
	exit 1
fi
