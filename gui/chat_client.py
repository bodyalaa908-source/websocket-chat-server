#!/usr/bin/env python3
"""
WebSocket Chat - desktop client (Tkinter).

Connects to the C server (wschat_server.exe). Nothing here is simulated:
every room, user list and message shown comes from the server.

    pip install -r gui\\requirements.txt
    python gui\\chat_client.py            (optional: --url ws://host:9001 --user name)
"""
import argparse
import time
import tkinter as tk
from tkinter import messagebox, ttk

from chat_connection import ChatConnection

DEFAULT_URL = "ws://localhost:9001"
MAX_TEXT_BYTES = 1000                    # must match TEXT_MAX in config.h
ROOM_REFRESH_MS = 5000


class Conversation:
    """One notebook tab: a room or a private chat."""

    def __init__(self, notebook, kind, name):
        self.kind, self.name = kind, name
        self.frame = ttk.Frame(notebook)
        self.users = []
        self.unread = 0
        self.text = tk.Text(self.frame, state="disabled", wrap="word", relief="flat",
                            padx=8, pady=6, font=("Segoe UI", 10), borderwidth=0)
        bar = ttk.Scrollbar(self.frame, command=self.text.yview)
        self.text.configure(yscrollcommand=bar.set)
        bar.pack(side="right", fill="y")
        self.text.pack(side="left", fill="both", expand=True)
        self.text.tag_configure("time", foreground="#8a8f98", font=("Segoe UI", 8))
        self.text.tag_configure("me", foreground="#0b5ed7", font=("Segoe UI", 10, "bold"))
        self.text.tag_configure("other", foreground="#1b7f3b", font=("Segoe UI", 10, "bold"))
        self.text.tag_configure("system", foreground="#8a8f98", font=("Segoe UI", 9, "italic"))
        self.text.tag_configure("error", foreground="#c62828", font=("Segoe UI", 9, "italic"))
        self.text.tag_configure("history", foreground="#6b7280")

    def title(self):
        base = ("# " if self.kind == "room" else "@ ") + self.name
        return f"{base} ({self.unread})" if self.unread else base

    def append(self, who, body, tag, ts=None, history=False):
        stamp = time.strftime("%H:%M", time.localtime(ts if ts else time.time()))
        self.text.configure(state="normal")
        self.text.insert("end", f"{stamp}  ", "time")
        if who:
            self.text.insert("end", f"{who}: ", tag)
            self.text.insert("end", body + "\n", "history" if history else ())
        else:
            self.text.insert("end", body + "\n", tag)
        self.text.configure(state="disabled")
        self.text.see("end")


class ChatApp:
    def __init__(self, root, url, user):
        self.root = root
        self.conn = ChatConnection()
        self.me = ""
        self.tabs = {}                   # (kind, lower-name) -> Conversation
        self.logged_in = False
        self.refresh_job = None

        root.title("WebSocket Chat")
        root.geometry("980x620")
        root.minsize(760, 460)
        self._build(url, user)
        self._set_state(False)
        root.protocol("WM_DELETE_WINDOW", self.on_quit)
        root.after(50, self.poll)

    # ------------------------------------------------------------------ UI
    def _build(self, url, user):
        top = ttk.Frame(self.root, padding=(10, 8))
        top.pack(fill="x")
        ttk.Label(top, text="Server").pack(side="left")
        self.url_var = tk.StringVar(value=url)
        self.url_entry = ttk.Entry(top, textvariable=self.url_var, width=26)
        self.url_entry.pack(side="left", padx=(4, 12))
        ttk.Label(top, text="Username").pack(side="left")
        self.user_var = tk.StringVar(value=user)
        self.user_entry = ttk.Entry(top, textvariable=self.user_var, width=16)
        self.user_entry.pack(side="left", padx=(4, 12))
        self.connect_btn = ttk.Button(top, text="Connect", command=self.on_connect)
        self.connect_btn.pack(side="left")
        self.disconnect_btn = ttk.Button(top, text="Disconnect", command=self.on_disconnect)
        self.disconnect_btn.pack(side="left", padx=6)
        self.status_dot = tk.Label(top, text="\u25cf", fg="#c62828", font=("Segoe UI", 14))
        self.status_dot.pack(side="right")
        self.status_var = tk.StringVar(value="Not connected")
        ttk.Label(top, textvariable=self.status_var).pack(side="right", padx=(0, 4))
        self.url_entry.bind("<Return>", lambda e: self.on_connect())
        self.user_entry.bind("<Return>", lambda e: self.on_connect())

        panes = ttk.PanedWindow(self.root, orient="horizontal")
        panes.pack(fill="both", expand=True, padx=10)

        left = ttk.Frame(panes, padding=(0, 0, 6, 0))
        ttk.Label(left, text="Rooms on server", font=("Segoe UI", 9, "bold")).pack(anchor="w")
        self.room_list = tk.Listbox(left, height=10, exportselection=False, activestyle="none")
        self.room_list.pack(fill="both", expand=True, pady=4)
        self.room_list.bind("<Double-Button-1>", self.on_room_double_click)
        self.room_var = tk.StringVar()
        entry = ttk.Entry(left, textvariable=self.room_var)
        entry.pack(fill="x")
        entry.bind("<Return>", lambda e: self.on_join())
        row = ttk.Frame(left)
        row.pack(fill="x", pady=4)
        self.join_btn = ttk.Button(row, text="Create / Join", command=self.on_join)
        self.join_btn.pack(side="left", expand=True, fill="x")
        self.leave_btn = ttk.Button(row, text="Leave", command=self.on_leave)
        self.leave_btn.pack(side="left", padx=(4, 0))
        self.refresh_btn = ttk.Button(left, text="Refresh list", command=self.request_rooms)
        self.refresh_btn.pack(fill="x")
        panes.add(left, weight=0)

        center = ttk.Frame(panes)
        self.notebook = ttk.Notebook(center)
        self.notebook.pack(fill="both", expand=True)
        self.notebook.bind("<<NotebookTabChanged>>", self.on_tab_changed)
        self.placeholder = ttk.Label(
            center, text="Connect, then create or join a room to start chatting.", foreground="#8a8f98")
        self.placeholder.place(relx=0.5, rely=0.45, anchor="center")
        panes.add(center, weight=1)

        right = ttk.Frame(panes, padding=(6, 0, 0, 0))
        self.users_label = ttk.Label(right, text="Users", font=("Segoe UI", 9, "bold"))
        self.users_label.pack(anchor="w")
        self.user_list = tk.Listbox(right, width=20, exportselection=False, activestyle="none")
        self.user_list.pack(fill="both", expand=True, pady=4)
        self.user_list.bind("<Double-Button-1>", self.on_user_double_click)
        ttk.Label(right, text="Double-click a user\nfor a private message",
                  foreground="#8a8f98", font=("Segoe UI", 8)).pack(anchor="w")
        panes.add(right, weight=0)

        bottom = ttk.Frame(self.root, padding=(10, 8))
        bottom.pack(fill="x")
        self.target_var = tk.StringVar(value="")
        ttk.Label(bottom, textvariable=self.target_var, width=22, foreground="#555").pack(side="left")
        self.msg_var = tk.StringVar()
        self.msg_entry = ttk.Entry(bottom, textvariable=self.msg_var)
        self.msg_entry.pack(side="left", fill="x", expand=True, padx=6)
        self.msg_entry.bind("<Return>", lambda e: self.on_send())
        self.send_btn = ttk.Button(bottom, text="Send", command=self.on_send)
        self.send_btn.pack(side="left")

    def _set_state(self, connected):
        self.logged_in = connected and self.logged_in
        for w in (self.url_entry, self.user_entry, self.connect_btn):
            w.configure(state="disabled" if connected else "normal")
        for w in (self.disconnect_btn, self.join_btn, self.leave_btn, self.refresh_btn,
                  self.send_btn, self.msg_entry):
            w.configure(state="normal" if connected else "disabled")

    def set_status(self, text, color):
        self.status_var.set(text)
        self.status_dot.configure(fg=color)

    # ------------------------------------------------------------ tab handling
    def current(self):
        sel = self.notebook.select()
        for conv in self.tabs.values():
            if str(conv.frame) == str(sel):
                return conv
        return None

    def open_tab(self, kind, name, select=True):
        key = (kind, name.lower())
        conv = self.tabs.get(key)
        if conv is None:
            conv = Conversation(self.notebook, kind, name)
            self.tabs[key] = conv
            self.notebook.add(conv.frame, text=conv.title())
            self.placeholder.place_forget()
        if select:
            self.notebook.select(conv.frame)
        return conv

    def close_tab(self, kind, name):
        conv = self.tabs.pop((kind, name.lower()), None)
        if conv is not None:
            self.notebook.forget(conv.frame)
            conv.frame.destroy()
        if not self.tabs:
            self.placeholder.place(relx=0.5, rely=0.45, anchor="center")
            self.target_var.set("")
            self.user_list.delete(0, "end")
            self.users_label.configure(text="Users")

    def retitle(self, conv):
        self.notebook.tab(conv.frame, text=conv.title())

    def on_tab_changed(self, _event=None):
        conv = self.current()
        if conv is None:
            return
        conv.unread = 0
        self.retitle(conv)
        if conv.kind == "room":
            self.target_var.set(f"Room: {conv.name}")
            self.show_users(conv)
            self.conn.send(type="users", room=conv.name)
        else:
            self.target_var.set(f"Private: {conv.name}")
            self.users_label.configure(text="Users")
            self.user_list.delete(0, "end")
        self.msg_entry.focus_set()

    def show_users(self, conv):
        self.users_label.configure(text=f"Users in #{conv.name} ({len(conv.users)})")
        self.user_list.delete(0, "end")
        for name in sorted(conv.users, key=str.lower):
            self.user_list.insert("end", name + ("  (you)" if name.lower() == self.me.lower() else ""))

    # ----------------------------------------------------------- user actions
    def on_connect(self):
        user = self.user_var.get().strip()
        url = self.url_var.get().strip()
        if not url.startswith("ws://") and not url.startswith("wss://"):
            url = "ws://" + url
            self.url_var.set(url)
        if not user:
            messagebox.showwarning("Username", "Please enter a username (3-20 letters, digits or _).")
            return
        self.me = user
        self.set_status(f"Connecting to {url} ...", "#e0a800")
        self._set_state(False)
        self.connect_btn.configure(state="disabled")
        self.conn.connect(url, user)

    def on_disconnect(self):
        self.conn.close()

    def on_join(self):
        room = self.room_var.get().strip()
        if room:
            self.conn.send(type="join", room=room)
            self.room_var.set("")

    def on_leave(self):
        conv = self.current()
        if conv is None:
            return
        if conv.kind == "room":
            self.conn.send(type="leave", room=conv.name)
        else:
            self.close_tab("pm", conv.name)

    def on_room_double_click(self, _event):
        sel = self.room_list.curselection()
        if sel:
            self.conn.send(type="join", room=self.room_list.get(sel[0]).split(" ")[0])

    def on_user_double_click(self, _event):
        sel = self.user_list.curselection()
        if sel:
            name = self.user_list.get(sel[0]).replace("  (you)", "")
            if name.lower() != self.me.lower():
                self.open_tab("pm", name)

    def on_send(self):
        text = self.msg_var.get()
        conv = self.current()
        if not text.strip():
            return
        if conv is None:
            self.set_status("Join a room first", "#e0a800")
            return
        if len(text.encode("utf-8")) > MAX_TEXT_BYTES:
            messagebox.showwarning("Message too long", f"Messages are limited to {MAX_TEXT_BYTES} bytes.")
            return
        if conv.kind == "room":
            ok = self.conn.send(type="msg", room=conv.name, text=text)
        else:
            ok = self.conn.send(type="pm", to=conv.name, text=text)
        if ok:
            self.msg_var.set("")

    def request_rooms(self):
        if self.logged_in:
            self.conn.send(type="rooms")

    def schedule_refresh(self):
        self.request_rooms()
        self.refresh_job = self.root.after(ROOM_REFRESH_MS, self.schedule_refresh)

    def on_quit(self):
        self.conn.close()
        self.root.destroy()

    # -------------------------------------------------------- network events
    def poll(self):
        try:
            while True:
                gen, kind, data = self.conn.events.get_nowait()
                if gen != self.conn.generation:
                    continue                    # leftover from an older connection
                if kind == "connected":
                    self.set_status("Connected - logging in ...", "#e0a800")
                    self._set_state(True)
                elif kind == "message":
                    self.handle(data)
                elif kind == "closed":
                    self.on_closed(data)
        except Exception as exc:                # empty queue ends the loop
            if exc.__class__.__name__ != "Empty":
                raise
        self.root.after(50, self.poll)

    def on_closed(self, reason):
        if self.refresh_job:
            self.root.after_cancel(self.refresh_job)
            self.refresh_job = None
        self.logged_in = False
        for conv in list(self.tabs.values()):
            conv.append(None, f"-- {reason} --", "error")
        self._set_state(False)
        self.set_status(reason if reason != "Disconnected" else "Not connected", "#c62828")
        self.room_list.delete(0, "end")
        self.user_list.delete(0, "end")

    def handle(self, m):
        kind = m.get("type")
        if kind == "login_ok":
            self.me = m["user"]
            self.logged_in = True
            self.set_status(f"Connected as {self.me}", "#2e9e4f")
            self.schedule_refresh()
        elif kind == "rooms":
            self.room_list.delete(0, "end")
            for item in filter(None, m.get("rooms", "").split(",")):
                name, _, count = item.rpartition(":")
                self.room_list.insert("end", f"{name}  ({count})")
        elif kind == "event":
            self.on_event(m)
        elif kind == "msg":
            self.on_chat(m)
        elif kind == "pm":
            self.on_pm(m)
        elif kind == "users":
            conv = self.tabs.get(("room", m.get("room", "").lower()))
            if conv is not None:
                conv.users = [u for u in m.get("users", "").split(",") if u]
                if self.current() is conv:
                    self.show_users(conv)
        elif kind == "error":
            self.on_error(m)

    def on_event(self, m):
        room, user, event = m["room"], m["user"], m["event"]
        mine = user.lower() == self.me.lower()
        if event == "join":
            if mine:
                self.open_tab("room", room)
                self.conn.send(type="rooms")
            conv = self.tabs.get(("room", room.lower()))
            if conv is None:
                return
            conv.append(None, "You joined the room" if mine else f"{user} joined", "system")
            self.conn.send(type="users", room=conv.name)
        elif event == "leave":
            if mine:
                self.close_tab("room", room)
                self.conn.send(type="rooms")
                return
            conv = self.tabs.get(("room", room.lower()))
            if conv is not None:
                conv.append(None, f"{user} left", "system")
                self.conn.send(type="users", room=conv.name)

    def bump(self, conv):
        if self.current() is not conv:
            conv.unread += 1
            self.retitle(conv)

    def on_chat(self, m):
        history = m.get("hist") == "1"
        conv = self.tabs.get(("room", m["room"].lower()))
        if conv is None and history:
            # The server replays the backlog BEFORE the "join" event, so the
            # tab for a room we are just entering may not exist yet.
            conv = self.open_tab("room", m["room"], select=False)
        if conv is None:
            return
        mine = m["from"].lower() == self.me.lower()
        conv.append(m["from"], m["text"], "me" if mine else "other", m.get("ts"), history=history)
        if not mine:
            self.bump(conv)

    def on_pm(self, m):
        mine = m["from"].lower() == self.me.lower()
        other = m["to"] if mine else m["from"]
        conv = self.open_tab("pm", other, select=False)
        conv.append(m["from"], m["text"], "me" if mine else "other", m.get("ts"))
        if not mine:
            self.bump(conv)

    def on_error(self, m):
        text = m.get("text", "error")
        self.set_status(text, "#c62828")
        conv = self.current()
        if conv is not None:
            conv.append(None, text, "error")
        if not self.logged_in:                  # e.g. username taken: let the user retry
            messagebox.showerror("Login failed", text)
            self.conn.close()


def main():
    parser = argparse.ArgumentParser(description="WebSocket chat client")
    parser.add_argument("--url", default=DEFAULT_URL)
    parser.add_argument("--user", default="")
    args = parser.parse_args()
    root = tk.Tk()
    try:
        ttk.Style().theme_use("vista" if "vista" in ttk.Style().theme_names() else "clam")
    except tk.TclError:
        pass
    ChatApp(root, args.url, args.user)
    root.mainloop()


if __name__ == "__main__":
    main()
