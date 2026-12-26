# Copyright 2026 Kvit
# Licensed under the Apache License, Version 2.0. See LICENSE-APACHE.
"""Standalone Windows reading session. No microphone, dictation hooks or network calls."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import queue
import threading
import time
import tkinter as tk
from tkinter import messagebox

from PIL import Image, ImageTk

import experiment as exp
from camera import Camera, advice

BG, TEXT, DIM, ACCENT, RED, PANEL = "#101a26", "#f6f9fb", "#bacad7", "#70ecd0", "#ff998a", "#203246"
INSTRUCTIONS = {
    "Read aloud": "Read each line clearly at a natural pace.",
    "Whisper": "Whisper each line at the same volume.",
    "Mouth silently": "Form the words without making any sound.",
}


class Session:
    def __init__(self, root, folder):
        self.root, self.folder = root, folder
        self.camera = None
        self.events = queue.SimpleQueue()
        self.state = "intro"
        self.message = ""
        self.space_down = False
        self.mode = tk.StringVar(value=exp.MODES[0])
        self.i = 0
        self.latest = None
        self.current = None
        root.title("Kvit Dictate  ·  Lip reading")
        root.configure(bg=BG)
        root.resizable(False, False)
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.bind("<KeyPress-space>", self.press)
        root.bind("<KeyRelease-space>", self.release)
        root.bind("<Escape>", lambda _: self.discard())
        root.bind("<BackSpace>", lambda _: self.redo())
        width, height = root.winfo_screenwidth(), root.winfo_screenheight()
        self.scale = min(1.65, width/1080, (height-90)/798)
        w, h = self.px(1000), self.px(798)
        root.geometry(f"{w}x{h}+{(width-w)//2}+{int((height-h)*.12)}")
        self.header = self.label(36, 26, 540, 32, 17, DIM, anchor="w")
        self.counter = self.label(590, 26, 374, 32, 17, ACCENT, anchor="e")
        self.bar = tk.Frame(root, bg=PANEL)
        self.place(self.bar, 36, 72, 928, 5)
        self.fill = tk.Frame(self.bar, bg=ACCENT)
        self.title = self.label(32, 98, 936, 145, 40, TEXT, bold=True)
        self.help = self.label(24, 251, 952, 48, 21, DIM)
        self.image = self.label(55, 319, 416, 234, 21, DIM)
        self.image.configure(bg=PANEL)
        self.status = self.label(507, 319, 450, 52, 25, ACCENT, anchor="w", bold=True)
        self.info = self.label(507, 378, 450, 171, 20, TEXT, anchor="nw", justify="left")
        self.note = self.label(28, 571, 944, 58, 19, DIM)
        self.primary = self.button(310, 650, 380, "Open camera", self.action, True)
        self.left = self.button(50, 650, 232, "Redo last", self.redo)
        self.right = self.button(718, 650, 232, "Pause", self.pause)
        self.footer = self.label(21, 733, 958, 42, 16, DIM)
        self.choices = []
        for j, mode in enumerate(exp.MODES):
            widget = tk.Radiobutton(root, text=mode, indicatoron=False, value=mode,
                                    variable=self.mode, command=self.intro,
                                    font=self.font(18, True), relief="flat", borderwidth=0,
                                    bg=PANEL, fg=TEXT, selectcolor="#155d57",
                                    activebackground="#27635f", activeforeground=TEXT, cursor="hand2")
            self.choices.append(widget)
        if (folder / "plan.json").exists():
            self.mode.set(json.loads((folder / "plan.json").read_text(encoding="utf-8"))["mode"])
            self.i = exp.open_session(folder, self.mode.get())
        if (folder / "results.json").exists():
            self.result(json.loads((folder / "results.json").read_text(encoding="utf-8")))
        elif self.i == len(exp.LINES):
            self.complete()
        else:
            self.intro()
        root.after(20, self.tick)

    def px(self, value):
        return round(self.scale * value)

    def font(self, size, bold=False):
        return "Segoe UI", -self.px(size), "bold" if bold else "normal"

    def place(self, widget, x, y, w, h):
        widget.place(x=self.px(x), y=self.px(y), width=self.px(w), height=self.px(h))

    def label(self, x, y, w, h, size, color, bold=False, **kw):
        widget = tk.Label(self.root, bg=BG, fg=color, font=self.font(size, bold),
                          wraplength=self.px(w-12), borderwidth=0, **kw)
        self.place(widget, x, y, w, h)
        return widget

    def button(self, x, y, w, text, command, primary=False):
        widget = tk.Button(self.root, text=text, command=command, relief="flat", borderwidth=0,
                           font=self.font(20, True), cursor="hand2", bg=ACCENT if primary else PANEL,
                           activebackground="#99ffea", activeforeground=BG, fg=BG if primary else TEXT,
                           disabledforeground="#738395", takefocus=False)
        self.place(widget, x, y, w, 64)
        return widget

    def progress(self):
        self.counter.configure(text=f"{self.i} of {len(exp.LINES)} saved")
        self.fill.place(x=0, y=0, relwidth=self.i/len(exp.LINES), relheight=1)

    def intro(self):
        self.state = "intro"
        self.progress()
        self.header.configure(text="KVIT DICTATE    /    LIP READING")
        self.title.configure(text="Personal lip reading session")
        self.help.configure(text=INSTRUCTIONS[self.mode.get()])
        self.image.configure(image="", text="Camera off")
        self.current = None
        self.status.configure(text="About 8–12 minutes", fg=ACCENT)
        self.info.configure(text="Read the text exactly as shown.\n\n60 lines train FLARE. Another 20 measure how well it reads new sentences before and after training.")
        if not (self.folder / "plan.json").exists():
            for j, widget in enumerate(self.choices):
                self.place(widget, 63+j*295, 575, 284, 53)
        self.primary.configure(text="Resume" if self.i else "Open camera", state="normal", bg=ACCENT)
        self.left.configure(state="disabled")
        self.right.configure(text="Close", state="normal", command=self.close)
        self.note.configure(text=self.message, fg=RED if self.message else DIM)
        self.footer.configure(text="Microphone off   ·   Only face and mouth crops are saved on this PC.   ·   You can pause and resume.")

    def press(self, event):
        if not self.space_down and self.state in ("ready", "recording") and self.primary["state"] != "disabled":
            self.action()
        self.space_down = True
        return "break"

    def release(self, event):
        self.space_down = False
        return "break"

    def action(self):
        if self.state == "intro":
            try:
                exp.open_session(self.folder, self.mode.get())
            except Exception as exc:
                messagebox.showerror("Cannot start", str(exc))
                return
            self.message = ""
            for widget in self.choices:
                widget.place_forget()
            self.camera = Camera(self.folder, self.events)
            self.camera.start()
            self.latest = None
            self.image.configure(text="Opening camera…")
            self.status.configure(text="Waiting for the camera")
            self.info.configure(text="Face the lens. Put the light in front of you and keep your mouth visible.")
            self.ready()
        elif self.state == "ready":
            if not self.latest or time.monotonic()-self.latest[0] > .4:
                return
            self.state = "recording"
            self.camera.commands.put(("start", self.i))
            self.primary.configure(text="Space   ·   Finish line", bg=RED)
            self.help.configure(text="Recording   ·   Read the line now", fg=RED)
            self.note.configure(text="Press Esc to discard this take if you miss a word.", fg=DIM)
            self.left.configure(state="disabled")
            self.right.configure(state="disabled")
        elif self.state == "recording":
            self.finish("finish")
        elif self.state == "complete":
            self.train()
        elif self.state == "result":
            os.startfile(self.folder)

    def ready(self):
        self.state = "ready"
        self.progress()
        self.header.configure(text=f"{self.mode.get().upper()}    /    LINE {self.i+1:02}")
        self.title.configure(text=exp.LINES[self.i])
        self.help.configure(text="Press Space to begin, then Space again after the last word.", fg=DIM)
        self.primary.configure(text="Space   ·   Begin", state="disabled", bg=ACCENT)
        self.left.configure(text="Redo last", state="normal" if self.i else "disabled")
        self.right.configure(text="Pause", command=self.pause, state="normal")
        self.note.configure(text=self.message, fg=RED if self.message else DIM)
        self.footer.configure(text="Backspace repeats the last line.    ·    The microphone stays off.    ·    Each finished line saves automatically.")

    def finish(self, cmd):
        self.state = "saving"
        self.camera.commands.put((cmd, self.i))
        self.primary.configure(text="Finishing…", state="disabled", bg=ACCENT)
        self.help.configure(text="Checking the recording…", fg=DIM)

    def discard(self):
        if self.state == "recording":
            self.finish("discard")

    def redo(self):
        if self.i and self.state in ("ready", "complete"):
            self.i -= 1
            self.message = ""
            if self.state == "complete":
                self.state = "intro"
                self.action()
            else:
                self.ready()

    def pause(self):
        self.state = "closing"
        self.camera.stopping.set()
        for b in (self.primary, self.left, self.right):
            b.configure(state="disabled")

    def show_frame(self, data):
        self.latest = data
        _, pixels, fps, width, contrast = data
        preview = Image.fromarray(pixels).resize((self.px(416), self.px(234)))
        self.current = ImageTk.PhotoImage(preview)
        self.image.configure(image=self.current, text="")
        hint = advice(fps, width, contrast)
        good = hint == "Ready"
        self.status.configure(text="Good view" if good else "Camera preview", fg=ACCENT if good else TEXT)
        self.info.configure(text=f"{fps:.1f} fps    ·    Mouth width {width} px\nContrast near lips {contrast} / 255\n\n"
                            + ("Keep this position and lighting." if good else hint))
        if self.state == "ready":
            self.primary.configure(state="normal" if width and fps >= 23 else "disabled")

    def tick(self):
        while not self.events.empty():
            kind, item = self.events.get()
            if kind == "closed":
                self.camera = self.latest = self.current = None
                self.image.configure(image="", text="Camera off")
                if self.i == len(exp.LINES):
                    self.complete()
                else:
                    self.intro()
            elif kind == "saved":
                self.i = item+1
                self.message = ""
                if self.i == len(exp.LINES):
                    self.pause()
                else:
                    self.ready()
            elif kind == "again":
                self.message = item
                self.ready()
            elif kind == "error":
                self.message = item
                if self.state == "training":
                    self.complete()
                    messagebox.showerror("Training stopped", item)
            elif kind == "log":
                self.info.configure(text=item.strip())
            elif kind == "result":
                self.result(item)
        if self.camera and self.state in ("ready", "recording", "saving"):
            frame = self.camera.preview
            if frame and frame is not self.latest:
                self.show_frame(frame)
            if self.state == "ready" and frame and time.monotonic()-frame[0] > .4:
                self.primary.configure(state="disabled")
        self.root.after(20, self.tick)

    def complete(self):
        self.state = "complete"
        self.progress()
        self.header.configure(text=self.mode.get().upper())
        self.title.configure(text="All 80 lines saved")
        self.help.configure(text="The camera is off. You can close this window and train later.", fg=DIM)
        self.image.configure(text="60 training sentences\n20 test sentences")
        self.status.configure(text="Ready to compare", fg=ACCENT)
        self.info.configure(text="FLARE will read the test clips twice, before and after training. The words on screen are the reference for scoring.")
        self.note.configure(text="Allow about half an hour for CPU training. You can use other apps while it runs.", fg=DIM)
        self.footer.configure(text="The personal model stays in this session folder. It does not change your dictation settings.")
        self.primary.configure(text="Train and compare", state="normal", bg=ACCENT)
        self.left.configure(state="normal")
        self.right.configure(text="Close", command=self.close, state="normal")

    def train(self):
        self.state = "training"
        self.title.configure(text="Comparing lip reading")
        self.help.configure(text="Leave this window open until the comparison finishes.")
        self.status.configure(text="Progress")
        self.note.configure(text="You can minimize this window.")
        self.left.configure(state="disabled")
        self.right.configure(state="disabled")
        self.primary.configure(text="Working…", state="disabled")

        def work():
            try:
                result = exp.run(self.folder, lambda line: self.events.put(("log", line)))
                self.events.put(("result", result))
            except Exception as exc:
                self.events.put(("error", str(exc)))
        threading.Thread(target=work, daemon=True).start()

    def result(self, report):
        self.state = "result"
        self.progress()
        stats = report["score"]
        self.header.configure(text="LIP READING    /    RESULTS")
        self.title.configure(text="Word error rate")
        self.help.configure(text="Lower is better. Both models read the same 20 test recordings.", fg=DIM)
        self.image.configure(text="Before training     {:.1%}\nAfter training        {:.1%}".format(
            stats["before"]/stats["words"], stats["after"]/stats["words"]))
        self.status.configure(text=f'{stats["words"]} reference words')
        self.info.configure(text="Word errors went from {before} to {after}.\nExact sentences went from {exact_before} to {exact_after} out of 20.".format(**stats))
        self.primary.configure(text="Open results folder", state="normal")
        self.note.configure(text="Open results.json for both readings of every test sentence.")
        self.footer.configure(text="Your installed dictation app is unchanged.")
        self.right.configure(text="Close", command=self.close, state="normal")
        self.left.configure(state="disabled")

    def close(self):
        if self.state == "training" and not messagebox.askyesno(
                "Stop training?", "You will need to restart training. The recordings will stay saved."):
            return
        if self.camera:
            self.camera.stopping.set()
            self.camera.join(timeout=2)
        self.root.destroy()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--folder", type=Path, required=True)
    args = parser.parse_args()
    ctypes.windll.user32.SetProcessDPIAware()
    root = tk.Tk()
    try:
        Session(root, args.folder)
        root.mainloop()
    except Exception as exc:
        messagebox.showerror("Cannot open the session", str(exc))
        raise
