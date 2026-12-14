#!/usr/bin/env python3
"""Graphical front end for build_port.py (Linux and Windows).

Run it with Python 3.8+ (tkinter included), or use the standalone
downloads made by package_gui.py (they bundle Python and start this script).
The build itself runs build_port.py in a child process; its output is shown live.
"""
import os
import queue
import shutil
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

FROZEN = getattr(sys, "frozen", False)
IS_WINDOWS = os.name == "nt"
APP_TITLE = "Duke Nukem 1+2 Port Builder"


def run_builder_cli(argv):
    """`--builder ...`: run build_port.py's command line in this process."""
    if FROZEN:
        sys.path.insert(0, getattr(sys, "_MEIPASS", ""))
    else:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        sys.stdout.reconfigure(line_buffering=True)
        sys.stderr.reconfigure(line_buffering=True)
    except AttributeError:
        pass
    import build_port
    sys.argv = ["build_port.py"] + argv
    build_port.main()


if __name__ == "__main__" and len(sys.argv) > 1 and sys.argv[1] == "--builder":
    run_builder_cli(sys.argv[2:])
    sys.exit(0)

import tkinter as tk  # noqa: E402  (not needed in --builder mode)
from tkinter import filedialog, messagebox, ttk  # noqa: E402

# Step messages build_port.py prints ("==> ..."), used for the progress bar.
STEPS_COMMON = ["Reading cartridge", "Verifying game files"]
STEPS_QEMU = ["Compiling controller", "Fetching qemu-arm", "Patched platform check", "Building runtime"]
STEPS_TARGET = {"linux": ["Writing Linux port"], "wsl": ["Writing Windows (WSL2)"],
                "windows": ["Downloading Debian armhf", "Writing native Windows port", "Patched platform check"]}


def expected_steps(targets):
    n = len(STEPS_COMMON) + 1  # + "Done."
    if targets & {"linux", "wsl"}:
        n += len(STEPS_QEMU)
    for t in targets:
        n += len(STEPS_TARGET[t])
    return n


def builder_command(args):
    if FROZEN:
        return [sys.executable, "--builder"] + args
    exe = Path(sys.executable)
    if exe.name.lower() == "pythonw.exe" and exe.with_name("python.exe").is_file():
        exe = exe.with_name("python.exe")  # console python for reliable pipes; CREATE_NO_WINDOW hides it
    return [str(exe), "-u", str(Path(__file__).resolve()), "--builder"] + args


def open_folder(path):
    if IS_WINDOWS:
        os.startfile(str(path))  # noqa: S606 - opening a folder the user built
    else:
        subprocess.Popen(["xdg-open", str(path)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


class App:
    def __init__(self, root):
        self.root = root
        self.proc = None
        self.lines = queue.Queue()
        self.started = 0.0
        self.steps_done = 0
        self.steps_total = 1
        self.out_dir = None
        self.cancelled = False

        root.title(APP_TITLE)
        root.minsize(720, 520)
        style = ttk.Style()
        if not IS_WINDOWS and "clam" in style.theme_names():
            style.theme_use("clam")

        frm = ttk.Frame(root, padding=12)
        frm.pack(fill="both", expand=True)
        frm.columnconfigure(1, weight=1)

        intro = ("Builds a PC version of Duke Nukem 1+2 Remastered from your own dump of the Evercade "
                 "Duke Nukem Collection 1 cartridge. The result contains the game: keep it to yourself.")
        ttk.Label(frm, text=intro, wraplength=680, justify="left").grid(row=0, column=0, columnspan=3, sticky="w")

        self.image = tk.StringVar()
        self.out = tk.StringVar()
        ttk.Label(frm, text="Cartridge image:").grid(row=1, column=0, sticky="w", pady=(12, 4))
        ttk.Entry(frm, textvariable=self.image).grid(row=1, column=1, sticky="ew", pady=(12, 4))
        ttk.Button(frm, text="Browse…", command=self.pick_image).grid(row=1, column=2, padx=(6, 0), pady=(12, 4))
        ttk.Label(frm, text="Output folder:").grid(row=2, column=0, sticky="w", pady=4)
        ttk.Entry(frm, textvariable=self.out).grid(row=2, column=1, sticky="ew", pady=4)
        ttk.Button(frm, text="Browse…", command=self.pick_out).grid(row=2, column=2, padx=(6, 0), pady=4)

        tf = ttk.LabelFrame(frm, text="Build for", padding=(8, 4))
        tf.grid(row=3, column=0, columnspan=3, sticky="ew", pady=8)
        self.t_windows = tk.BooleanVar(value=True)
        self.t_linux = tk.BooleanVar(value=not IS_WINDOWS)
        self.t_wsl = tk.BooleanVar(value=False)
        self.engine = tk.StringVar(value="auto")
        self.engine_row = None
        if IS_WINDOWS:
            # On Windows only the native port is offered: it needs no containers, WSL or compiler.
            ttk.Label(tf, text="Windows (native Duke12.exe)").grid(row=0, column=0, sticky="w")
            ttk.Label(tf, text="The Linux package can only be built on Linux.", foreground="gray").grid(
                row=1, column=0, sticky="w")
        else:
            ttk.Checkbutton(tf, text="Windows (native Duke12.exe)", variable=self.t_windows,
                            command=self.update_engine_row).grid(row=0, column=0, sticky="w")
            ttk.Checkbutton(tf, text="Linux (x86_64)", variable=self.t_linux,
                            command=self.update_engine_row).grid(row=0, column=1, sticky="w", padx=16)
            ttk.Checkbutton(tf, text="Windows via WSL2 (older package)", variable=self.t_wsl,
                            command=self.update_engine_row).grid(row=0, column=2, sticky="w")

            # Only the Linux and WSL packages need a container engine; the native Windows build doesn't.
            ef = self.engine_row = ttk.Frame(frm)
            ef.grid(row=4, column=0, columnspan=3, sticky="ew")
            ttk.Label(ef, text="Container engine (Linux/WSL only):").pack(side="left")
            eb = ttk.Combobox(ef, textvariable=self.engine, values=["auto", "podman", "docker"], width=8,
                              state="readonly")
            eb.pack(side="left", padx=6)
            eb.bind("<<ComboboxSelected>>", lambda _e: self.check_engine())
            self.engine_status = ttk.Label(ef, text="checking…")
            self.engine_status.pack(side="left", padx=6)

        bf = ttk.Frame(frm)
        bf.grid(row=5, column=0, columnspan=3, sticky="ew", pady=(10, 4))
        self.build_btn = ttk.Button(bf, text="Build", command=self.start)
        self.build_btn.pack(side="left")
        self.cancel_btn = ttk.Button(bf, text="Cancel", command=self.cancel, state="disabled")
        self.cancel_btn.pack(side="left", padx=6)
        self.open_btn = ttk.Button(bf, text="Open output folder", command=lambda: open_folder(self.out_dir),
                                   state="disabled")
        self.open_btn.pack(side="left")
        self.status = ttk.Label(bf, text="")
        self.status.pack(side="right")

        self.progress = ttk.Progressbar(frm, mode="determinate", maximum=100)
        self.progress.grid(row=6, column=0, columnspan=3, sticky="ew", pady=4)

        lf = ttk.Frame(frm)
        lf.grid(row=7, column=0, columnspan=3, sticky="nsew", pady=(4, 0))
        frm.rowconfigure(7, weight=1)
        self.log = tk.Text(lf, height=16, wrap="none", font=("Consolas" if IS_WINDOWS else "Monospace", 9),
                           state="disabled", background="#1e1e1e", foreground="#d4d4d4", insertbackground="white")
        ys = ttk.Scrollbar(lf, orient="vertical", command=self.log.yview)
        xs = ttk.Scrollbar(lf, orient="horizontal", command=self.log.xview)
        self.log.configure(yscrollcommand=ys.set, xscrollcommand=xs.set)
        self.log.tag_configure("step", foreground="#4fc1ff")
        self.log.tag_configure("error", foreground="#f48771")
        self.log.grid(row=0, column=0, sticky="nsew")
        ys.grid(row=0, column=1, sticky="ns")
        xs.grid(row=1, column=0, sticky="ew")
        lf.columnconfigure(0, weight=1)
        lf.rowconfigure(0, weight=1)

        root.protocol("WM_DELETE_WINDOW", self.on_close)
        self.engine_checked = False
        self.update_engine_row()
        root.after(100, self.pump)

    # ---------- inputs ----------
    def pick_image(self):
        p = filedialog.askopenfilename(title="Duke Nukem Collection 1 cartridge dump",
                                       filetypes=[("Cartridge images", "*.img *.iso *.bin"), ("All files", "*")])
        if p:
            self.image.set(p)
            if not self.out.get():
                base = Path(p).parent / "duke12-port"
                cand, i = base, 2
                while cand.exists() and any(cand.iterdir()):
                    cand, i = base.with_name(f"duke12-port-{i}"), i + 1
                self.out.set(str(cand))

    def pick_out(self):
        p = filedialog.askdirectory(title="Folder for the port (must be empty or new)")
        if p:
            self.out.set(p)

    def update_engine_row(self):
        if self.engine_row is None:
            return
        if self.targets() & {"linux", "wsl"}:
            self.engine_row.grid()
            if not self.engine_checked:
                self.engine_checked = True
                self.check_engine()
        else:
            self.engine_row.grid_remove()

    def check_engine(self):
        self.engine_status.configure(text="checking…", foreground="")
        choice = self.engine.get()

        def work():
            names = ["podman", "docker"] if choice == "auto" else [choice]
            found = [n for n in names if shutil.which(n)]
            msg, ok = None, False
            for n in found:
                try:
                    r = subprocess.run([n, "info"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                       timeout=30)
                    if r.returncode == 0:
                        msg, ok = f"{n} is ready", True
                        break
                    msg = f"{n} is installed but not running"
                except (OSError, subprocess.TimeoutExpired):
                    msg = f"{n} didn't respond"
            if not found:
                msg = "podman or docker is needed"
            self.root.after(0, lambda: self.engine_status.configure(
                text=msg, foreground="#2e7d32" if ok else "#c62828"))
        threading.Thread(target=work, daemon=True).start()

    # ---------- build ----------
    def targets(self):
        t = set()
        if self.t_windows.get():
            t.add("windows")
        if self.t_linux.get() and not IS_WINDOWS:
            t.add("linux")
        if self.t_wsl.get() and not IS_WINDOWS:
            t.add("wsl")
        return t

    def start(self):
        image = Path(self.image.get().strip())
        out_text = self.out.get().strip()
        targets = self.targets()
        if not image.is_file():
            messagebox.showerror(APP_TITLE, "Choose your cartridge image (.img) first.")
            return
        if not out_text:
            messagebox.showerror(APP_TITLE, "Choose an output folder.")
            return
        out = Path(out_text)
        if out.exists() and any(out.iterdir()):
            messagebox.showerror(APP_TITLE, f"{out} isn't empty. Choose a new or empty folder.")
            return
        if not targets:
            messagebox.showerror(APP_TITLE, "Pick at least one thing to build.")
            return
        self.out_dir = out
        self.out_existed = out.exists()
        self.cancelled = False
        self.steps_total = expected_steps(targets)
        self.steps_done = 0
        self.progress["value"] = 0
        self.log.configure(state="normal")
        self.log.delete("1.0", "end")
        self.log.configure(state="disabled")
        self.build_btn.state(["disabled"])
        self.cancel_btn.state(["!disabled"])
        self.open_btn.state(["disabled"])
        self.status.configure(text="")
        self.started = time.time()

        args = [str(image), "--target", ",".join(sorted(targets)), "--out", str(out)]
        if self.engine.get() != "auto" and targets & {"linux", "wsl"}:
            args += ["--engine", self.engine.get()]
        self.append("build_port " + " ".join(f'"{a}"' if " " in a else a for a in args) + "\n", "step")
        env = dict(os.environ, PYTHONUNBUFFERED="1")
        kw = {"creationflags": subprocess.CREATE_NO_WINDOW} if IS_WINDOWS else {"start_new_session": True}
        self.proc = subprocess.Popen(builder_command(args), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     stdin=subprocess.DEVNULL, env=env, **kw)
        threading.Thread(target=self.reader, args=(self.proc,), daemon=True).start()

    def reader(self, proc):
        for raw in iter(proc.stdout.readline, b""):
            self.lines.put(raw.decode("utf-8", "replace"))
        proc.wait()
        self.lines.put(("__exit__", proc.returncode))

    def pump(self):
        try:
            while True:
                item = self.lines.get_nowait()
                if isinstance(item, tuple):
                    self.finished(item[1])
                else:
                    self.handle_line(item)
        except queue.Empty:
            pass
        if self.proc and self.proc.poll() is None:
            el = int(time.time() - self.started)
            self.status.configure(text=f"{el // 60}:{el % 60:02d}")
        self.root.after(100, self.pump)

    def handle_line(self, line):
        tag = None
        if line.startswith("==> "):
            tag = "step"
            self.steps_done += 1
            frac = self.steps_done / max(self.steps_total, 1)
            self.progress["value"] = min(99, int(frac * 100)) if not line.startswith("==> Done") else 100
        elif line.startswith("error:"):
            tag = "error"
        self.append(line, tag)

    def append(self, text, tag=None):
        self.log.configure(state="normal")
        self.log.insert("end", text, tag)
        self.log.see("end")
        self.log.configure(state="disabled")

    def finished(self, code):
        self.proc = None
        self.build_btn.state(["!disabled"])
        self.cancel_btn.state(["disabled"])
        if self.cancelled:
            self.remove_partial_output()
            self.status.configure(text="Cancelled")
            return
        if code != 0:
            self.status.configure(text="Failed")
            messagebox.showerror(APP_TITLE, "The build failed. The log shows why (look for lines starting "
                                            "with 'error:').")
            return
        self.progress["value"] = 100
        self.status.configure(text="Done")
        self.open_btn.state(["!disabled"])
        d = self.out_dir
        hint = []
        if (d / "windows" / "Duke12.exe").exists():
            hint.append(f"Windows: copy the 'windows' folder to the PC and run Duke12.exe.")
        if (d / "linux" / "duke12.sh").exists():
            hint.append("Linux: run linux/duke12.sh.")
        if (d / "windows-wsl").exists():
            hint.append("WSL: in 'windows-wsl', run Install.cmd, then Duke12.cmd.")
        messagebox.showinfo(APP_TITLE, f"The port is ready in\n{d}\n\n" + "\n".join(hint))

    def cancel(self):
        if not self.proc:
            return
        self.cancelled = True
        self.append("\nCancelling…\n", "error")
        if IS_WINDOWS:
            subprocess.run(["taskkill", "/T", "/F", "/PID", str(self.proc.pid)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           creationflags=subprocess.CREATE_NO_WINDOW)
            self.cleanup_after_kill()
        else:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)  # the builder removes its own work folder
            except ProcessLookupError:
                pass

    def cleanup_after_kill(self):
        """taskkill doesn't let the builder clean up; remove what this run left behind."""
        time.sleep(1)
        for d in self.out_dir.parent.glob("duke12-build-tmp-*"):
            try:
                if d.is_dir() and d.stat().st_mtime >= self.started - 5:
                    shutil.rmtree(d, ignore_errors=True)
            except OSError:
                pass

    def remove_partial_output(self):
        """The output folder was new or empty when the build started: don't leave half a port behind."""
        if not self.out_dir or not self.out_dir.exists():
            return
        if not self.out_existed:
            shutil.rmtree(self.out_dir, ignore_errors=True)
            return
        for child in self.out_dir.iterdir():
            if child.is_dir() and not child.is_symlink():
                shutil.rmtree(child, ignore_errors=True)
            else:
                child.unlink(missing_ok=True)

    def on_close(self):
        if self.proc and not messagebox.askyesno(APP_TITLE, "A build is running. Cancel it and quit?"):
            return
        if self.proc:
            self.cancel()
        self.root.destroy()


def main():
    if IS_WINDOWS:
        try:
            import ctypes
            ctypes.windll.shcore.SetProcessDpiAwareness(1)
        except (OSError, AttributeError):
            pass
    root = tk.Tk()
    App(root)
    root.mainloop()


if __name__ == "__main__":
    main()
