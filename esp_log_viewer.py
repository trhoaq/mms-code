"""View ESP32-S3 TCP logs. Run with Python 3 and the standard Tkinter library."""

import codecs
import os
import queue
import re
import socket
import sys
import threading
import time
import tkinter as tk
from pathlib import Path
from tkinter import messagebox, scrolledtext, ttk


DEFAULT_PORT = 5000
DISCOVERY_REQUEST = b"MMS_DISCOVER_V1"
DISCOVERY_PREFIX = b"MMS_ESP32S3_V1:"
ANSI_ESCAPE = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
MAX_LOG_LINES = 10000


def configure_tk_runtime():
    # Windows virtual environments may miss the base Python Tcl/Tk search path.
    if sys.platform == "win32":
        library_root = Path(sys.base_prefix) / "tcl"
        for variable, folder, entry in [
            ("TCL_LIBRARY", f"tcl{tk.TclVersion}", "init.tcl"),
            ("TK_LIBRARY", f"tk{tk.TkVersion}", "tk.tcl"),
        ]:
            library = library_root / folder
            if (library / entry).is_file():
                os.environ.setdefault(variable, str(library))


def discover_esp(port, stop_event, timeout=3.0):
    """Return the first matching ESP address advertised on the local network."""
    deadline = time.monotonic() + timeout
    next_broadcast = 0.0
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as discovery:
        discovery.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        discovery.bind(("", 0))
        discovery.settimeout(0.25)
        while not stop_event.is_set() and time.monotonic() < deadline:
            now = time.monotonic()
            if now >= next_broadcast:
                discovery.sendto(DISCOVERY_REQUEST, ("255.255.255.255", port))
                next_broadcast = now + 0.75
            try:
                response, sender = discovery.recvfrom(128)
            except socket.timeout:
                continue
            if response.startswith(DISCOVERY_PREFIX):
                try:
                    tcp_port = int(response[len(DISCOVERY_PREFIX):])
                except ValueError:
                    continue
                if 1 <= tcp_port <= 65535:
                    return sender[0], tcp_port
    raise OSError("Chưa tìm thấy ESP. Kiểm tra cùng mạng LAN hoặc nhập IP thủ công.")


class LogReader(threading.Thread):
    """Receive logs in the background and pass UI events through a queue."""

    def __init__(self, host, port, events):
        super().__init__(daemon=True)
        self.host = host
        self.port = port
        self.events = events
        self.stop_event = threading.Event()
        self.socket_lock = threading.Lock()
        self.connection = None

    def post(self, kind, value=""):
        # Bound memory use when the window is busy or minimized.
        try:
            self.events.put_nowait((kind, value))
        except queue.Full:
            try:
                self.events.get_nowait()
            except queue.Empty:
                pass
            self.events.put_nowait((kind, value))

    def stop(self):
        self.stop_event.set()
        with self.socket_lock:
            if self.connection is not None:
                try:
                    self.connection.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

    def receive_logs(self, connection):
        decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
        pending = ""
        try:
            while not self.stop_event.is_set():
                try:
                    data = connection.recv(4096)
                except socket.timeout:
                    continue
                if not data:
                    raise ConnectionError("ESP đã đóng kết nối.")
                pending += decoder.decode(data)
                last_newline = pending.rfind("\n")
                if last_newline >= 0:
                    self.post("log", ANSI_ESCAPE.sub("", pending[:last_newline + 1]))
                    pending = pending[last_newline + 1:]
                if len(pending) > 8192:
                    self.post("log", ANSI_ESCAPE.sub("", pending) + "\n")
                    pending = ""
        finally:
            pending += decoder.decode(b"", final=True)
            if pending:
                self.post("log", ANSI_ESCAPE.sub("", pending) + "\n")

    def run(self):
        try:
            while not self.stop_event.is_set():
                try:
                    address = (self.host, self.port)
                    if not self.host:
                        self.post("status", "Đang tìm ESP trong mạng LAN…")
                        address = discover_esp(self.port, self.stop_event)
                    if self.stop_event.is_set():
                        break
                    self.post("status", f"Đang kết nối {address[0]}:{address[1]}…")
                    with socket.create_connection(address, timeout=3.0) as connection:
                        connection.settimeout(1.0)
                        with self.socket_lock:
                            self.connection = connection
                        if self.stop_event.is_set():
                            break
                        self.post("status", f"Đã kết nối {address[0]}:{address[1]}")
                        self.post("log", f"\n--- Đã kết nối {address[0]}:{address[1]} ---\n")
                        self.receive_logs(connection)
                except OSError as error:
                    if not self.stop_event.is_set():
                        self.post("status", f"{error} Thử lại sau 2 giây…")
                finally:
                    with self.socket_lock:
                        self.connection = None
                if self.stop_event.wait(2.0):
                    break
        finally:
            self.post("finished")


class LogViewer:
    def __init__(self, root):
        self.root = root
        self.reader = None
        self.events = queue.Queue(maxsize=512)
        self.host = tk.StringVar()
        self.port = tk.StringVar(value=str(DEFAULT_PORT))
        self.status = tk.StringVar(value="Sẵn sàng. Để trống IP để tự tìm ESP trong mạng LAN.")

        root.title("ESP32-S3 Log Viewer")
        root.geometry("1060x620")
        root.minsize(720, 400)

        toolbar = ttk.Frame(root, padding=12)
        toolbar.pack(fill=tk.X)
        ttk.Label(toolbar, text="IP ESP").pack(side=tk.LEFT)
        self.host_entry = ttk.Entry(toolbar, textvariable=self.host, width=25)
        self.host_entry.pack(side=tk.LEFT, padx=(8, 16))
        ttk.Label(toolbar, text="Cổng").pack(side=tk.LEFT)
        self.port_entry = ttk.Entry(toolbar, textvariable=self.port, width=7)
        self.port_entry.pack(side=tk.LEFT, padx=8)
        self.connect_button = ttk.Button(toolbar, text="Kết nối", command=self.toggle_connection)
        self.connect_button.pack(side=tk.LEFT, padx=(8, 0))
        ttk.Button(toolbar, text="Xóa log", command=self.clear_log).pack(side=tk.RIGHT)

        self.log = scrolledtext.ScrolledText(
            root, wrap=tk.NONE, state=tk.DISABLED, background="#111827",
            foreground="#e5e7eb", insertbackground="#e5e7eb", font=("Consolas", 11),
            padx=12, pady=12,
        )
        self.log.pack(fill=tk.BOTH, expand=True, padx=12)
        ttk.Label(root, textvariable=self.status, padding=12, wraplength=1000).pack(fill=tk.X)

        root.protocol("WM_DELETE_WINDOW", self.close)
        root.bind("<Return>", lambda event: self.toggle_connection())
        root.after(100, self.poll_events)
        self.host_entry.focus_set()

    def toggle_connection(self):
        if self.reader is not None:
            self.reader.stop()
            self.connect_button.configure(state=tk.DISABLED)
            self.status.set("Đang ngắt kết nối…")
            return

        host = self.host.get().strip()
        try:
            port = int(self.port.get())
            if not 1 <= port <= 65535:
                raise ValueError
            if host:
                socket.inet_pton(socket.AF_INET, host)
        except (ValueError, OSError):
            messagebox.showerror("Địa chỉ chưa hợp lệ", "Nhập IP dạng 192.168.1.100 và cổng từ 1 đến 65535.")
            return

        self.reader = LogReader(host, port, self.events)
        self.host_entry.configure(state=tk.DISABLED)
        self.port_entry.configure(state=tk.DISABLED)
        self.connect_button.configure(text="Ngắt kết nối")
        self.reader.start()

    def append_log(self, text):
        follow_tail = self.log.yview()[1] >= 0.99
        self.log.configure(state=tk.NORMAL)
        self.log.insert(tk.END, text)
        line_count = int(self.log.index("end-1c").split(".")[0])
        if line_count > MAX_LOG_LINES:
            self.log.delete("1.0", f"{line_count - MAX_LOG_LINES + 1}.0")
        self.log.configure(state=tk.DISABLED)
        if follow_tail:
            self.log.see(tk.END)

    def clear_log(self):
        self.log.configure(state=tk.NORMAL)
        self.log.delete("1.0", tk.END)
        self.log.configure(state=tk.DISABLED)

    def poll_events(self):
        for _ in range(100):
            try:
                kind, value = self.events.get_nowait()
            except queue.Empty:
                break
            if kind == "log":
                self.append_log(value)
            elif kind == "status":
                self.status.set(value)
            elif kind == "finished":
                self.reader = None
                self.host_entry.configure(state=tk.NORMAL)
                self.port_entry.configure(state=tk.NORMAL)
                self.connect_button.configure(text="Kết nối", state=tk.NORMAL)
                self.status.set("Đã ngắt kết nối.")
        self.root.after(100, self.poll_events)

    def close(self):
        if self.reader is not None:
            self.reader.stop()
        self.root.destroy()


if __name__ == "__main__":
    configure_tk_runtime()
    window = tk.Tk()
    LogViewer(window)
    window.mainloop()
