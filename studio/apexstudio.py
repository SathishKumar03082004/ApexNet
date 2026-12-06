"""ApexStudio desktop application."""

import argparse
import math
import os
import secrets
import time
import tkinter as tk
from tkinter import filedialog, ttk

from workspace import Replay, Settings, Workspace, apexnet

BG = "#0e1521"
SIDE = "#121c2b"
PANEL = "#162233"
FIELD = "#101b2a"
LINE = "#2a3a50"
TEXT = "#eaf1fa"
MUTED = "#a4b6cc"
ACCENT = "#6ce1ca"
BLUE = "#81b7ff"
RED = "#ff8399"
AMBER = "#ffcb82"
FONT = "Segoe UI" if os.name == "nt" else "TkDefaultFont"
MONO = "Consolas" if os.name == "nt" else "TkFixedFont"


class Studio:
    PAGES = ("Overview", "Server", "Players", "World", "Packets",
             "Simulator", "Replay", "Console", "Load Test")

    def __init__(self, root, library=None):
        self.root = root
        self.model = Workspace(library)
        self.page = None
        self.pages = {}
        self.nav = {}
        self.replay = None
        self.playing = False
        self.play_position = 0.0
        self.play_started = 0.0
        self.last_packet_view = None
        self.last_console = None
        self.after = None
        root.title("ApexStudio")
        root.geometry("1250x790")
        root.minsize(940, 640)
        root.configure(bg=BG)
        self.style()
        self.layout()
        self.show("Overview")
        self.root.protocol("WM_DELETE_WINDOW", self.close)
        self.root.bind("<Control-l>", lambda _: self.show("Console"))
        self.update()

    def style(self):
        style = ttk.Style(self.root)
        style.theme_use("clam")
        style.configure(".", font=(FONT, 10), foreground=TEXT, background=BG)
        style.configure("TButton", background="#25374d", foreground=TEXT, borderwidth=0,
                        padding=(12, 8), focusthickness=1, focuscolor=ACCENT)
        style.map("TButton", background=[("active", "#304960"), ("disabled", "#1c293b")],
                  foreground=[("disabled", MUTED)])
        style.configure("Accent.TButton", background=ACCENT, foreground="#102721")
        style.map("Accent.TButton", background=[("active", "#9aeadc"), ("disabled", "#28463f")])
        style.configure("TEntry", fieldbackground=FIELD, foreground=TEXT, bordercolor=LINE,
                        insertcolor=TEXT, padding=6, lightcolor=FIELD, darkcolor=FIELD)
        style.configure("TCombobox", fieldbackground=FIELD, foreground=TEXT, background=FIELD,
                        bordercolor=LINE, arrowcolor=TEXT, padding=4)
        style.map("TCombobox", fieldbackground=[("readonly", FIELD)],
                  foreground=[("readonly", TEXT)], selectbackground=[("readonly", FIELD)])
        style.configure("Treeview", background=PANEL, fieldbackground=PANEL,
                        foreground=TEXT, borderwidth=0, rowheight=29)
        style.configure("Treeview.Heading", background="#203249", foreground=MUTED,
                        padding=7, relief="flat", font=(FONT, 9, "bold"))
        style.map("Treeview", background=[("selected", "#245349")], foreground=[("selected", TEXT)])
        style.configure("Vertical.TScrollbar", background=LINE, troughcolor=FIELD, borderwidth=0)
        style.configure("TScale", background=PANEL, troughcolor=FIELD)
        style.configure("TCheckbutton", background=PANEL, foreground=TEXT)
        style.map("TCheckbutton", background=[("active", PANEL)])

    @staticmethod
    def frame(parent, bg=BG, **options):
        return tk.Frame(parent, bg=bg, **options)

    @staticmethod
    def label(parent, text="", bg=BG, color=TEXT, size=10, bold=False, **options):
        return tk.Label(parent, text=text, bg=bg, fg=color, font=(FONT, size, "bold" if bold else "normal"),
                        anchor="w", **options)

    def button(self, parent, caption, action, primary=False):
        return ttk.Button(parent, text=caption, command=lambda: self.safe(action),
                          style="Accent.TButton" if primary else "TButton")

    def safe(self, operation):
        try:
            operation()
        except (OSError, AttributeError, KeyError, TypeError, ValueError, RuntimeError, tk.TclError) as error:
            self.message.set(str(error))
            self.model.log(error)

    def layout(self):
        sidebar = self.frame(self.root, SIDE, width=216)
        sidebar.pack(side="left", fill="y")
        sidebar.pack_propagate(False)
        brand = self.frame(sidebar, SIDE)
        brand.pack(fill="x", padx=18, pady=(26, 22))
        icon = tk.Canvas(brand, width=33, height=33, bg=SIDE, highlightthickness=0)
        icon.pack(side="left", padx=(0, 9))
        icon.create_polygon(16, 3, 31, 29, 22, 29, 16, 17, 10, 29, 1, 29, fill=ACCENT, outline="")
        self.label(brand, "ApexStudio", SIDE, size=16, bold=True).pack(side="left")
        self.label(sidebar, "WORKSPACE", SIDE, MUTED, 8, True).pack(fill="x", padx=22, pady=(4, 7))
        for name in self.PAGES:
            widget = tk.Button(sidebar, text=name, anchor="w", padx=17, pady=9, relief="flat", bd=0,
                               bg=SIDE, fg=MUTED, activebackground="#223449", activeforeground=TEXT,
                               font=(FONT, 10), cursor="hand2", command=lambda name=name: self.show(name))
            widget.pack(fill="x", padx=9, pady=1)
            self.nav[name] = widget
        footer = self.frame(sidebar, SIDE)
        footer.pack(side="bottom", fill="x", padx=21, pady=18)
        self.label(footer, "ApexNet developer tools", SIDE, MUTED, 9).pack(fill="x")

        main = self.frame(self.root)
        main.pack(side="left", fill="both", expand=True)
        top = self.frame(main)
        top.pack(fill="x", padx=26, pady=(20, 12))
        self.title = self.label(top, size=24, bold=True)
        self.title.pack(side="left")
        self.status = self.label(top, "● Offline", LINE, MUTED, 10, True, padx=12, pady=7)
        self.status.pack(side="right")
        self.address = self.label(top, "", BG, MUTED, 10, padx=12)
        self.address.pack(side="right")
        self.content = self.frame(main)
        self.content.pack(fill="both", expand=True, padx=26, pady=(0, 8))
        self.message = tk.StringVar()
        self.label(main, color=AMBER, textvariable=self.message).pack(fill="x", padx=26, pady=(0, 8))
        builders = (self.overview, self.server_page, self.players_page, self.world_page,
                    self.packets_page, self.simulator_page, self.replay_page, self.console_page, self.load_page)
        for name, build in zip(self.PAGES, builders):
            page = self.frame(self.content)
            self.pages[name] = page
            build(page)

    def show(self, name):
        if self.page:
            self.pages[self.page].pack_forget()
            self.nav[self.page].configure(bg=SIDE, fg=MUTED)
        self.page = name
        self.nav[name].configure(bg="#23413e", fg=ACCENT)
        self.title.configure(text=name)
        self.pages[name].pack(fill="both", expand=True)
        self.render()

    def panel(self, parent, title, detail=None):
        box = self.frame(parent, PANEL, highlightbackground=LINE, highlightthickness=1)
        self.label(box, title, PANEL, size=13, bold=True).pack(fill="x", padx=16, pady=(13, 3))
        if detail:
            self.label(box, detail, PANEL, MUTED, 9, wraplength=700, justify="left").pack(fill="x", padx=16)
        body = self.frame(box, PANEL)
        body.pack(fill="both", expand=True, padx=16, pady=(10, 14))
        return box, body

    def cards(self, parent, captions):
        strip = self.frame(parent)
        strip.pack(fill="x", pady=(0, 12))
        values = []
        for column, title in enumerate(captions):
            strip.columnconfigure(column, weight=1, uniform="card")
            box = self.frame(strip, PANEL, highlightbackground=LINE, highlightthickness=1)
            box.grid(row=0, column=column, sticky="nsew", padx=(0 if column == 0 else 10, 0))
            self.label(box, title, PANEL, MUTED, 9, True).pack(fill="x", padx=13, pady=(10, 0))
            value = self.label(box, "—", PANEL, ACCENT, 21, True)
            value.pack(fill="x", padx=13, pady=(0, 9))
            values.append(value)
        return values

    def line(self, parent, *controls):
        row = self.frame(parent, PANEL)
        row.pack(fill="x", pady=(0, 8))
        for label, control in controls:
            cell = self.frame(row, PANEL)
            cell.pack(side="left", fill="x", expand=True, padx=(0, 12))
            self.label(cell, label, PANEL, MUTED, 9, True).pack(fill="x", pady=(0, 4))
            control(cell).pack(fill="x")
        return row

    def entry(self, variable, secret=False):
        return lambda parent: ttk.Entry(parent, textvariable=variable, show="•" if secret else "")

    def table(self, parent, columns, height=8):
        pane = self.frame(parent, PANEL)
        pane.pack(fill="both", expand=True)
        ids = tuple(name for name, _ in columns)
        tree = ttk.Treeview(pane, columns=ids, show="headings", height=height)
        for name, width in columns:
            tree.heading(name, text=name)
            tree.column(name, width=width, minwidth=45, anchor="w")
        scroll = ttk.Scrollbar(pane, orient="vertical", command=tree.yview)
        horizontal = ttk.Scrollbar(pane, orient="horizontal", command=tree.xview)
        tree.configure(yscrollcommand=scroll.set, xscrollcommand=horizontal.set)
        pane.rowconfigure(0, weight=1)
        pane.columnconfigure(0, weight=1)
        tree.grid(row=0, column=0, sticky="nsew")
        scroll.grid(row=0, column=1, sticky="ns")
        horizontal.grid(row=1, column=0, sticky="ew")
        return tree

    @staticmethod
    def rows(tree, values):
        existing = set(tree.get_children())
        for item, row in values:
            item = str(item)
            if item in existing:
                existing.remove(item)
                if tuple(str(v) for v in tree.item(item, "values")) != tuple(str(v) for v in row):
                    tree.item(item, values=row)
            else:
                tree.insert("", "end", iid=item, values=row)
        if existing:
            tree.delete(*existing)

    def overview(self, page):
        actions = self.frame(page)
        actions.pack(fill="x", pady=(0, 12))
        self.button(actions, "Start server", self.start_server, True).pack(side="left", padx=(0, 8))
        self.button(actions, "Server settings", lambda: self.show("Server")).pack(side="left", padx=(0, 8))
        self.button(actions, "Run load test", lambda: self.show("Load Test")).pack(side="left")
        self.overview_cards = self.cards(page, ("Connected players", "Mean RTT", "Estimated loss", "Simulation rate"))
        chart, body = self.panel(page, "Network activity", "Mean client RTT and aggregate UDP throughput")
        chart.pack(fill="both", expand=True, pady=(0, 12))
        self.graph = tk.Canvas(body, bg=FIELD, height=230, highlightthickness=0)
        self.graph.pack(fill="both", expand=True)
        self.graph.bind("<Configure>", lambda _: self.draw_graph())
        counters, body = self.panel(page, "Server counters")
        counters.pack(fill="x")
        self.counters = self.label(body, bg=PANEL, color=MUTED, size=10, justify="left")
        self.counters.pack(fill="x")

    def server_page(self, page):
        box, body = self.panel(page, "Dedicated server", "Settings take effect on the next start. Port 0 selects an available port.")
        box.pack(fill="x")
        defaults = {"address": "127.0.0.1", "port": "45000", "tick": "20", "capacity": "32",
                    "bandwidth": "128", "threads": "2", "account": os.environ.get("APEXNET_USER", "player"),
                    "key": os.environ.get("APEXNET_KEY") or secrets.token_hex(32)}
        self.config = {key: tk.StringVar(value=value) for key, value in defaults.items()}
        for group in ((("Bind address", "address"), ("UDP port", "port"), ("Tick rate (Hz)", "tick")),
                      (("Player capacity", "capacity"), ("Bandwidth per peer (KiB/s)", "bandwidth"),
                       ("Packet workers", "threads"))):
            self.line(body, *((name, self.entry(self.config[key])) for name, key in group))
        self.line(body, ("Account", self.entry(self.config["account"])),
                  ("Connection key", self.entry(self.config["key"], True)))
        row = self.frame(body, PANEL)
        row.pack(fill="x", pady=(0, 12))
        self.button(row, "Generate key", lambda: self.config["key"].set(secrets.token_hex(32))).pack(side="left", padx=(0, 8))
        self.button(row, "Copy key", self.copy_key).pack(side="left")
        row = self.frame(body, PANEL)
        row.pack(fill="x")
        self.button(row, "Start server", self.start_server, True).pack(side="left", padx=(0, 8))
        self.button(row, "Stop server", self.stop_server).pack(side="left")
        library = self.model.library or "System library search path"
        self.label(page, "Native library  " + library, color=MUTED, size=9,
                   wraplength=850, justify="left").pack(fill="x", pady=(14, 0))

    def start_server(self):
        if self.model.running:
            self.message.set("The server is already running.")
            return
        if self.model.server:
            self.model.stop()
        values = {key: value.get().strip() for key, value in self.config.items()}
        self.model.start(Settings(values["address"], int(values["port"]), int(values["tick"]),
                                  int(values["capacity"]), int(values["bandwidth"]), int(values["threads"]),
                                  values["account"], values["key"]))
        self.message.set("")

    def stop_server(self):
        self.model.stop()
        self.message.set("Server stopped.")

    def copy_key(self):
        self.root.clipboard_clear()
        self.root.clipboard_append(self.config["key"].get())
        self.message.set("Connection key copied.")

    def players_page(self, page):
        box, body = self.panel(page, "Connected players", "Select a player to change team or role, or disconnect them.")
        box.pack(fill="both", expand=True)
        tools = self.frame(body, PANEL)
        tools.pack(fill="x", pady=(0, 9))
        for caption, action in (("Assign Red", "red"), ("Assign Blue", "blue"), ("Spectate", "spectate"),
                                ("Allow play", "play"), ("Kick", "kick")):
            self.button(tools, caption, lambda action=action: self.player_action(action)).pack(side="left", padx=(0, 7))
        self.players = self.table(body, (("Player ID", 120), ("Endpoint", 158), ("Room", 60),
            ("Role", 85), ("Team", 70), ("RTT", 72), ("Jitter", 72), ("Loss", 65), ("Up / down", 122)))

    def player_action(self, action):
        selected = self.players.selection()
        if not selected:
            raise ValueError("Select a player first.")
        self.model.admin(action, selected[0])
        self.message.set("Player action queued. See Console for the result.")

    def arena(self, parent):
        canvas = tk.Canvas(parent, bg=FIELD, highlightthickness=1, highlightbackground=LINE)
        canvas.pack(fill="both", expand=True)
        canvas.bind("<Configure>", lambda _: self.render())
        return canvas

    def world_page(self, page):
        box, body = self.panel(page, "Live world", "Authoritative player and marker positions by room")
        box.pack(fill="both", expand=True)
        toolbar = self.frame(body, PANEL)
        toolbar.pack(fill="x", pady=(0, 9))
        self.room = tk.StringVar(value="All rooms")
        self.rooms = ttk.Combobox(toolbar, textvariable=self.room, state="readonly", width=15,
                                  values=["All rooms"])
        self.rooms.pack(side="left")
        self.rooms.bind("<<ComboboxSelected>>", lambda _: self.render())
        self.world_count = self.label(toolbar, "", PANEL, MUTED, 9, padx=12)
        self.world_count.pack(side="left")
        self.world = self.arena(body)

    def packets_page(self, page):
        box, body = self.panel(page, "Packet capture", "Inspect the UDP wire. Encrypted packets display ciphertext and framing.")
        box.pack(fill="both", expand=True)
        toolbar = self.frame(body, PANEL)
        toolbar.pack(fill="x", pady=(0, 9))
        self.direction = tk.StringVar(value="All directions")
        combo = ttk.Combobox(toolbar, textvariable=self.direction, state="readonly", width=16,
                             values=["All directions", "RX", "TX", "DROP"])
        combo.pack(side="left")
        combo.bind("<<ComboboxSelected>>", lambda _: self.render())
        self.capture_enabled = tk.BooleanVar(value=True)
        ttk.Checkbutton(toolbar, text="Capture live", variable=self.capture_enabled,
                        command=lambda: self.model.set_trace(self.capture_enabled.get())).pack(side="left", padx=14)
        self.button(toolbar, "Clear", self.clear_packets).pack(side="right")
        self.packet_count = self.label(toolbar, "", PANEL, MUTED, 9, padx=10)
        self.packet_count.pack(side="right")
        split = ttk.Panedwindow(body, orient="vertical")
        split.pack(fill="both", expand=True)
        tablepane, detailpane = self.frame(split, PANEL), self.frame(split, PANEL)
        split.add(tablepane, weight=3)
        split.add(detailpane, weight=2)
        self.packets = self.table(tablepane, (("Time (s)", 105), ("Direction", 95),
            ("Endpoint", 190), ("Bytes", 82), ("Wire type", 190)), 7)
        self.packets.bind("<<TreeviewSelect>>", lambda _: self.packet_details())
        self.details = self.textbox(detailpane, 7)
        self.set_text(self.details, "Select a packet to inspect its wire bytes.")

    def clear_packets(self):
        self.model.packets.clear()
        self.last_packet_view = None
        self.set_text(self.details, "Select a packet to inspect its wire bytes.")
        self.render()

    def packet_details(self):
        selected = self.packets.selection()
        if selected:
            packet = next((value for value in self.model.packets if str(value.number) == selected[0]), None)
            if packet:
                self.set_text(self.details, packet.details())

    def simulator_page(self, page):
        box, body = self.panel(page, "Outbound network conditions",
                               "Apply delay, random jitter, and loss to server-to-client UDP traffic.")
        box.pack(fill="x")
        self.sim_vars = [tk.StringVar(value="0") for _ in range(3)]
        self.line(body, *((label, self.entry(value)) for label, value in
                         zip(("Latency (ms)", "Jitter ± (ms)", "Packet loss (%)"), self.sim_vars)))
        row = self.frame(body, PANEL)
        row.pack(fill="x")
        self.button(row, "Apply conditions", self.apply_sim, True).pack(side="left", padx=(0, 8))
        self.button(row, "Reset to clean", self.clean_sim).pack(side="left")
        self.sim_active = self.label(body, bg=PANEL, color=ACCENT, pady=8)
        self.sim_active.pack(fill="x")

    def apply_sim(self):
        self.model.simulate(*(int(value.get()) for value in self.sim_vars))
        self.message.set("Network conditions applied.")
        self.render()

    def clean_sim(self):
        for value in self.sim_vars:
            value.set("0")
        self.apply_sim()

    def replay_page(self, page):
        box, body = self.panel(page, "World recordings", "Record live world snapshots or open a saved replay for offline playback.")
        box.pack(fill="both", expand=True)
        tools = self.frame(body, PANEL)
        tools.pack(fill="x", pady=(0, 9))
        self.record_button = self.button(tools, "Record", self.toggle_record, True)
        self.record_button.pack(side="left", padx=(0, 8))
        self.button(tools, "Open replay", self.open_replay).pack(side="left", padx=(0, 8))
        self.play_button = self.button(tools, "Play", self.toggle_play)
        self.play_button.pack(side="left")
        self.replay_label = self.label(tools, "", PANEL, MUTED, 9, padx=12)
        self.replay_label.pack(side="left")
        self.play_bar = ttk.Scale(body, from_=0, to=1, orient="horizontal", command=self.seek)
        self.play_bar.pack(fill="x", pady=(0, 9))
        self.seek_guard = False
        self.replay_world = self.arena(body)

    def toggle_record(self):
        if self.model.recorder:
            self.model.stop_recording()
        else:
            path = filedialog.asksaveasfilename(title="Record world state", defaultextension=".apexreplay",
                                                 filetypes=[("ApexStudio replay", "*.apexreplay")])
            if path:
                self.model.record(path)
        self.render()

    def open_replay(self):
        path = filedialog.askopenfilename(title="Open replay",
                                          filetypes=[("ApexStudio replay", "*.apexreplay"), ("All files", "*")])
        if path:
            self.replay = Replay(path)
            self.playing = False
            self.play_position = 0
            self.play_bar.configure(to=max(.01, self.replay.duration))
            self.render()

    def toggle_play(self):
        if not self.replay:
            raise ValueError("Open a replay first.")
        if self.playing:
            self.playing = False
        else:
            if self.play_position >= self.replay.duration:
                self.play_position = 0
            self.playing = True
            self.play_started = time.monotonic() - self.play_position
        self.render()

    def seek(self, value):
        if self.replay and not self.seek_guard:
            self.play_position = min(float(value), self.replay.duration)
            if self.playing:
                self.play_started = time.monotonic() - self.play_position
            self.render()

    def textbox(self, parent, height):
        container = self.frame(parent, PANEL)
        container.pack(fill="both", expand=True)
        widget = tk.Text(container, height=height, bg=FIELD, fg=TEXT, font=(MONO, 10),
                         padx=12, pady=9, highlightthickness=0, relief="flat", wrap="none", state="disabled")
        scrollbar = ttk.Scrollbar(container, orient="vertical", command=widget.yview)
        widget.configure(yscrollcommand=scrollbar.set)
        scrollbar.pack(side="right", fill="y")
        widget.pack(side="left", fill="both", expand=True)
        return widget

    @staticmethod
    def set_text(widget, value, end=False):
        widget.configure(state="normal")
        widget.delete("1.0", "end")
        widget.insert("1.0", value)
        if end:
            widget.see("end")
        widget.configure(state="disabled")

    def console_page(self, page):
        box, body = self.panel(page, "Server console", "Enter help to list local server commands.")
        box.pack(fill="both", expand=True)
        entryrow = self.frame(body, PANEL)
        entryrow.pack(side="bottom", fill="x", pady=(8, 0))
        self.console_input = tk.StringVar()
        entry = ttk.Entry(entryrow, textvariable=self.console_input)
        entry.pack(side="left", fill="x", expand=True, padx=(0, 8))
        entry.bind("<Return>", lambda _: self.safe(self.console_command))
        self.button(entryrow, "Run", self.console_command, True).pack(side="right")
        self.console = self.textbox(body, 15)

    def console_command(self):
        line = self.console_input.get().strip()
        self.console_input.set("")
        if line == "clear":
            self.model.logs.clear()
        elif line == "start":
            self.start_server()
        else:
            self.model.command(line)
            if line.split(maxsplit=1)[0:1] == ["simulate"]:
                for variable, value in zip(self.sim_vars, self.model.simulation):
                    variable.set(str(value))
        self.render()

    def load_page(self, page):
        self.load_cards = self.cards(page, ("Connected now", "Peak connected", "Snapshots received", "Elapsed"))
        box, body = self.panel(page, "Virtual clients", "Authenticated clients join the running server and generate movement traffic.")
        box.pack(fill="x", pady=(0, 12))
        self.load_count, self.load_seconds = tk.StringVar(value="8"), tk.StringVar(value="15")
        self.line(body, ("Client count", self.entry(self.load_count)), ("Duration (seconds)", self.entry(self.load_seconds)))
        row = self.frame(body, PANEL)
        row.pack(fill="x")
        self.button(row, "Start load test", self.start_load, True).pack(side="left", padx=(0, 8))
        self.button(row, "Cancel test", self.cancel_load).pack(side="left")
        results, result_body = self.panel(page, "Test results")
        results.pack(fill="x")
        self.load_result = self.label(result_body, "No test has run.", PANEL, MUTED)
        self.load_result.pack(fill="x")

    def start_load(self):
        self.model.start_load(int(self.load_count.get()), int(self.load_seconds.get()))
        self.message.set("")
        self.render()

    def cancel_load(self):
        if self.model.load:
            self.model.load.cancel.set()
            self.model.log("Load test cancellation requested.")

    def draw_graph(self):
        canvas = self.graph
        w, h = canvas.winfo_width(), canvas.winfo_height()
        canvas.delete("all")
        if w < 80 or h < 80:
            return
        history = list(self.model.history)[-75:]
        series = (
            ("LATENCY  /  MS", ACCENT, [self.average(item, "rtt") for item in history]),
            ("BANDWIDTH  /  KiB/s", BLUE, [(item.get("up", 0) + item.get("down", 0)) / 1024 for item in history]),
        )
        if not history:
            canvas.create_text(w/2, h/2, text="Start a server to collect live metrics", fill=MUTED, font=(FONT, 12))
            return
        for index, (label, color, values) in enumerate(series):
            band = h / 2
            top, bottom = index * band + 28, (index + 1) * band - 12
            left, right = 52, w - 16
            maximum = max(1, math.ceil(max(values)))
            canvas.create_text(15, index * band + 14, text=label, anchor="w", fill=MUTED, font=(FONT, 9, "bold"))
            for fraction in (0, .5, 1):
                y = bottom - fraction * (bottom - top)
                canvas.create_line(left, y, right, y, fill=LINE)
                canvas.create_text(43, y, text=f"{maximum * fraction:g}", anchor="e", fill=MUTED, font=(MONO, 8))
            if len(values) > 1:
                xy = [(left + i * (right - left)/max(1, len(values)-1),
                       bottom - value / maximum * (bottom - top)) for i, value in enumerate(values)]
                canvas.create_line(*[number for point in xy for number in point], fill=color, width=2)

    def draw_arena(self, canvas, frame, room=None):
        canvas.delete("all")
        width, height = canvas.winfo_width(), canvas.winfo_height()
        if width < 50 or height < 50:
            return
        scale = min((width - 32) / 800, (height - 32) / 600)
        x0, y0 = (width - 800 * scale) / 2, (height - 600 * scale) / 2
        canvas.create_rectangle(x0, y0, x0 + 800 * scale, y0 + 600 * scale, outline=LINE, fill="#101a29")
        for x in range(100, 800, 100):
            canvas.create_line(x0 + x * scale, y0, x0 + x * scale, y0 + 600 * scale, fill="#1f3147")
        for y in range(100, 600, 100):
            canvas.create_line(x0, y0 + y * scale, x0 + 800 * scale, y0 + y * scale, fill="#1f3147")
        entities = [entity for entity in frame.get("entities", []) if room is None or entity["room"] == room]
        if not entities:
            canvas.create_text(width/2, height/2, text="No entities in view", fill=MUTED, font=(FONT, 12))
        teams = {player.get("id"): player.get("team") for player in frame.get("players", [])
                 if isinstance(player, dict)}
        for entity in entities:
            x, y = x0 + entity["x"] * scale, y0 + entity["y"] * scale
            if entity["type"] == 1:
                color = {"Red": RED, "Blue": BLUE}.get(teams.get(entity["id"]), ACCENT)
                canvas.create_oval(x-6, y-6, x+6, y+6, fill=color, width=2, outline=FIELD)
            else:
                color = AMBER
                canvas.create_polygon(x, y-6, x+6, y, x, y+6, x-6, y, fill=color, outline=FIELD)
            canvas.create_text(x+10, y-9, text=f"#{entity['id']}", anchor="w", fill=color, font=(MONO, 8))
        if frame:
            canvas.create_text(12, 8, text=f"TICK {frame.get('tick', 0)}", anchor="nw", fill=MUTED, font=(MONO, 9))

    @staticmethod
    def average(frame, key):
        peers = frame.get("players", [])
        return sum(peer.get(key, 0) for peer in peers) / max(1, len(peers))

    def render(self):
        if not self.page:
            return
        running = self.model.running
        self.status.configure(text="● Online" if running else "● Offline",
                              bg="#23413e" if running else LINE, fg=ACCENT if running else MUTED)
        if self.model.server and not running:
            if self.model.server.state == apexnet.SERVER_STARTING:
                self.status.configure(text="● Starting", fg=AMBER)
            elif self.model.server.state == apexnet.SERVER_FAILED:
                self.status.configure(text="● Failed", fg=RED)
        if self.model.server and self.model.settings:
            self.address.configure(text=f"{self.model.settings.address} : {self.model.server.port or self.model.settings.port}")
        else:
            self.address.configure(text="")
        frame = self.model.frame
        players = frame.get("players", [])
        if self.page == "Overview":
            capacity = frame.get("capacity")
            values = (f"{len(players)} / {capacity}" if capacity else str(len(players)),
                      f"{self.average(frame, 'rtt'):.1f} ms", f"{self.average(frame, 'loss'):.1f}%",
                      f"{frame.get('tick_hz', 0):.1f} Hz")
            for label, value in zip(self.overview_cards, values):
                label.configure(text=value)
            self.counters.configure(text=f"Tick {frame.get('tick', 0)}   ·   Sent {frame.get('sent', 0):,}   ·   "
                f"Received {frame.get('received', 0):,}   ·   Simulated drops {frame.get('drops', 0):,}   ·   "
                f"Rejected {frame.get('rejected', 0):,}")
            self.draw_graph()
        elif self.page == "Players":
            self.rows(self.players, [(p["id"], (p["id"], p["endpoint"], p["room"], p["role"], p["team"],
                f"{p['rtt']:.1f} ms", f"{p['jitter']:.1f} ms", f"{p['loss']:.1f}%",
                f"{p['up']/1024:.1f} / {p['down']/1024:.1f} KiB/s")) for p in players])
        elif self.page == "World":
            entities = frame.get("entities", [])
            room_values = ["All rooms"] + [str(room) for room in sorted({p["room"] for p in players if p["room"]})]
            self.rooms.configure(values=room_values)
            if self.room.get() not in room_values:
                self.room.set(room_values[0])
            room = int(self.room.get()) if self.room.get().isdigit() else None
            count = sum(room is None or entity["room"] == room for entity in entities)
            self.world_count.configure(text=f"{count} {'entity' if count == 1 else 'entities'}")
            self.draw_arena(self.world, frame, room)
        elif self.page == "Packets":
            direction = self.direction.get()
            key = self.model.sequence, direction, len(self.model.packets)
            if key != self.last_packet_view:
                self.last_packet_view = key
                visible = [packet for packet in self.model.packets
                           if direction == "All directions" or packet.direction == direction][-250:]
                self.rows(self.packets, [(packet.number, (f"{packet.time:.3f}", packet.direction, packet.endpoint,
                           len(packet.data), packet.kind)) for packet in reversed(visible)])
                # Newly captured packets should appear at the top without clearing selection.
                for index, packet in enumerate(reversed(visible)):
                    self.packets.move(str(packet.number), "", index)
            self.packet_count.configure(text=f"{len(self.model.packets)} retained  ·  {frame.get('skipped_trace', 0)} skipped")
        elif self.page == "Simulator":
            latency, jitter, loss = self.model.simulation
            self.sim_active.configure(text=f"Applied   {latency} ms latency   ·   ±{jitter} ms jitter   ·   {loss}% loss")
        elif self.page == "Replay":
            self.record_button.configure(text="Stop recording" if self.model.recorder else "Record")
            self.play_button.configure(text="Pause" if self.playing else "Play")
            capture = f"Recording {self.model.recorder.count} frames" if self.model.recorder else ""
            label = f"{self.play_position:.1f} / {self.replay.duration:.1f} s" if self.replay else "No replay loaded"
            self.replay_label.configure(text=label + ("   ·   " + capture if capture else ""))
            self.seek_guard = True
            self.play_bar.set(self.play_position)
            self.seek_guard = False
            self.draw_arena(self.replay_world, self.replay.frame_at(self.play_position) if self.replay else frame)
        elif self.page == "Console":
            log = tuple(self.model.logs)
            if log != self.last_console:
                self.last_console = log
                self.set_text(self.console, "\n".join(f"{stamp}   {message}" for stamp, message in log), True)
        elif self.page == "Load Test":
            load = self.model.load
            progress = load.progress if load else {}
            for label, value in zip(self.load_cards, (progress.get("connected", 0), progress.get("peak", 0),
                progress.get("snapshots", 0), f"{progress.get('elapsed', 0):.1f} s")):
                label.configure(text=value)
            if load:
                state = "Finished" if progress["done"] else "Running"
                self.load_result.configure(text=progress["error"] or f"{state}   ·   {progress['launched']} launched"
                    f"   ·   {progress['sent']/1024:.1f} KiB sent   ·   {progress['received']/1024:.1f} KiB received")

    def update(self):
        def refresh():
            self.model.poll()
            if self.playing and self.replay:
                self.play_position = min(self.replay.duration, time.monotonic() - self.play_started)
                if self.play_position >= self.replay.duration:
                    self.playing = False
            self.render()
        self.safe(refresh)
        self.after = self.root.after(125, self.update)

    def close(self):
        if self.after:
            self.root.after_cancel(self.after)
        self.safe(self.model.stop)
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description="ApexStudio graphical ApexNet workspace")
    parser.add_argument("--library", help="Path to the ApexNet shared library")
    parser.add_argument("--start", action="store_true", help="Start the default loopback server")
    parser.add_argument("--port", type=int, help="Override the default UDP port (0 selects an available port)")
    options = parser.parse_args()
    root = tk.Tk()
    app = Studio(root, options.library)
    if options.port is not None:
        app.config["port"].set(str(options.port))
    if options.start:
        app.safe(app.start_server)
    root.mainloop()


if __name__ == "__main__":
    main()
