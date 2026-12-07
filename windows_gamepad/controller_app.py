"""Small Windows GUI for connecting the Arduino to a virtual Xbox 360 pad."""

from __future__ import annotations

import argparse
import queue
import threading
import time
import tkinter as tk
from tkinter import messagebox, ttk

import serial
from serial.tools import list_ports

from gamepad_core import (
    DEFAULT_SENSITIVITY,
    DEFAULT_TRIGGER_THRESHOLD_CM,
    MAX_SENSITIVITY,
    MIN_SENSITIVITY,
    apply_frame,
    parse_frame,
    reset_gamepad,
    trigger_value,
)


BAUD_RATE = 115200
FRAME_TIMEOUT_SECONDS = 0.8
REOPEN_ON_TIMEOUT_SECONDS = 2.5
POLL_INTERVAL_MS = 10
MAX_BUFFER_BYTES = 2048
RECONNECT_INTERVAL_SECONDS = 1.0
ARDUINO_VID = 0x2341
ARDUINO_UNO_R4_WIFI_PID = 0x1002


class ControllerApp:
    def __init__(
        self,
        root: tk.Tk,
        startup_port: str | None = None,
        invert_left_y=True,
        invert_right_y=True,
        invert_left_x=True,
        invert_right_x=True,
        left_sensitivity: float = DEFAULT_SENSITIVITY,
        right_sensitivity: float = DEFAULT_SENSITIVITY,
    ):
        self.root = root
        self.root.title("PSX Controller · 虚拟 Xbox 手柄")
        self.root.geometry("490x495")
        self.root.resizable(False, False)

        self.events: queue.Queue = queue.Queue()
        self.stop_event: threading.Event | None = None
        self.reader_thread: threading.Thread | None = None
        self.vgamepad = None
        self.gamepad = None
        self.port_labels: dict[str, str] = {}
        self.pending_error: str | None = None
        self.current_port: str | None = None

        self.port_var = tk.StringVar()
        self.status_var = tk.StringVar(value="未连接")
        self.axes_var = tk.StringVar(value="左摇杆  X: 0   Y: 0       右摇杆  X: 0   Y: 0")
        self.buttons_var = tk.StringVar(value="A：松开   B：松开   X：松开   Y：松开")
        self.extra_buttons_var = tk.StringVar(value="LT：松开   L3：松开   R3：松开")
        self.threshold_var = tk.StringVar(value=str(DEFAULT_TRIGGER_THRESHOLD_CM))
        self.trigger_status_var = tk.StringVar(value="距离：无数据    RT：0%")
        self._last_threshold = DEFAULT_TRIGGER_THRESHOLD_CM
        self.invert_left_x_var = tk.BooleanVar(value=invert_left_x)
        self.invert_right_x_var = tk.BooleanVar(value=invert_right_x)
        self.invert_left_y_var = tk.BooleanVar(value=invert_left_y)
        self.invert_right_y_var = tk.BooleanVar(value=invert_right_y)
        left_init = self._clamp_sensitivity(left_sensitivity)
        right_init = self._clamp_sensitivity(right_sensitivity)
        self.left_sensitivity_var = tk.DoubleVar(value=left_init)
        self.right_sensitivity_var = tk.DoubleVar(value=right_init)
        self.left_sensitivity_label_var = tk.StringVar(value=f"{left_init:.2f}x")
        self.right_sensitivity_label_var = tk.StringVar(value=f"{right_init:.2f}x")
        self._build_ui()
        self.refresh_ports(preferred=startup_port)
        self.root.protocol("WM_DELETE_WINDOW", self.close)
        self.root.after(POLL_INTERVAL_MS, self._poll_events)

    def _build_ui(self) -> None:
        frame = ttk.Frame(self.root, padding=18)
        frame.pack(fill="both", expand=True)

        ttk.Label(frame, text="Arduino → 虚拟 Xbox 360 手柄", font=("Microsoft YaHei UI", 14, "bold")).pack(anchor="w")
        ttk.Label(frame, text="连接后映射两个摇杆与 A/B/X/Y；串口为 115200 波特率。", wraplength=440).pack(anchor="w", pady=(4, 14))

        port_row = ttk.Frame(frame)
        port_row.pack(fill="x")
        ttk.Label(port_row, text="串口").pack(side="left")
        self.port_combo = ttk.Combobox(port_row, textvariable=self.port_var, state="readonly", width=30)
        self.port_combo.pack(side="left", padx=(8, 8))
        self.refresh_button = ttk.Button(port_row, text="刷新", command=self.refresh_ports)
        self.refresh_button.pack(side="left")

        action_row = ttk.Frame(frame)
        action_row.pack(fill="x", pady=(14, 12))
        self.connect_button = ttk.Button(action_row, text="连接手柄", command=self.connect)
        self.connect_button.pack(side="left")
        self.disconnect_button = ttk.Button(action_row, text="断开", command=self.disconnect, state="disabled")
        self.disconnect_button.pack(side="left", padx=(8, 0))
        ttk.Label(action_row, textvariable=self.status_var).pack(side="left", padx=(14, 0))

        ttk.Separator(frame).pack(fill="x", pady=4)
        ttk.Label(frame, textvariable=self.axes_var, font=("Consolas", 10)).pack(anchor="w", pady=(10, 4))
        ttk.Label(frame, textvariable=self.buttons_var).pack(anchor="w", pady=(2, 2))
        ttk.Label(frame, textvariable=self.extra_buttons_var).pack(anchor="w", pady=(0, 8))

        trigger_row = ttk.Frame(frame)
        trigger_row.pack(fill="x", pady=(0, 6))
        ttk.Label(trigger_row, text="RT 开始距离（3–400 cm）").pack(side="left")
        threshold_spin = ttk.Spinbox(trigger_row, from_=3, to=400, width=5, textvariable=self.threshold_var)
        threshold_spin.pack(side="left", padx=6)
        threshold_spin.bind("<FocusOut>", lambda event: self.threshold_var.set(str(self._trigger_threshold())))
        ttk.Label(trigger_row, textvariable=self.trigger_status_var).pack(side="left", padx=(8, 0))

        invert_x_row = ttk.Frame(frame)
        invert_x_row.pack(fill="x")
        ttk.Checkbutton(invert_x_row, text="反转左摇杆 X", variable=self.invert_left_x_var).pack(side="left")
        ttk.Checkbutton(invert_x_row, text="反转右摇杆 X", variable=self.invert_right_x_var).pack(side="left", padx=(12, 0))

        invert_row = ttk.Frame(frame)
        invert_row.pack(fill="x")
        ttk.Checkbutton(invert_row, text="反转左摇杆 Y", variable=self.invert_left_y_var).pack(side="left")
        ttk.Checkbutton(invert_row, text="反转右摇杆 Y", variable=self.invert_right_y_var).pack(side="left", padx=(12, 0))

        left_sens_row = ttk.Frame(frame)
        left_sens_row.pack(fill="x", pady=(10, 2))
        ttk.Label(left_sens_row, text="左摇杆灵敏度", width=11).pack(side="left")
        ttk.Scale(
            left_sens_row,
            from_=MIN_SENSITIVITY,
            to=MAX_SENSITIVITY,
            orient="horizontal",
            variable=self.left_sensitivity_var,
            command=self._on_left_sensitivity_change,
        ).pack(side="left", fill="x", expand=True, padx=(6, 8))
        ttk.Label(left_sens_row, textvariable=self.left_sensitivity_label_var, font=("Consolas", 10), width=6).pack(side="left")

        right_sens_row = ttk.Frame(frame)
        right_sens_row.pack(fill="x", pady=(2, 4))
        ttk.Label(right_sens_row, text="右摇杆灵敏度", width=11).pack(side="left")
        ttk.Scale(
            right_sens_row,
            from_=MIN_SENSITIVITY,
            to=MAX_SENSITIVITY,
            orient="horizontal",
            variable=self.right_sensitivity_var,
            command=self._on_right_sensitivity_change,
        ).pack(side="left", fill="x", expand=True, padx=(6, 8))
        ttk.Label(right_sens_row, textvariable=self.right_sensitivity_label_var, font=("Consolas", 10), width=6).pack(side="left")
        ttk.Button(right_sens_row, text="重置", width=5, command=self._reset_sensitivity).pack(side="left", padx=(4, 0))

        ttk.Label(frame, text="关闭 VOFA 和串口监视器后再连接，避免 COM 口被占用。", foreground="#555555").pack(anchor="w", pady=(10, 0))

    @staticmethod
    def _clamp_sensitivity(value: float) -> float:
        clamped = max(MIN_SENSITIVITY, min(MAX_SENSITIVITY, float(value)))
        return round(clamped * 20) / 20

    def _on_left_sensitivity_change(self, raw_value: str) -> None:
        snapped = self._clamp_sensitivity(float(raw_value))
        self.left_sensitivity_label_var.set(f"{snapped:.2f}x")

    def _on_right_sensitivity_change(self, raw_value: str) -> None:
        snapped = self._clamp_sensitivity(float(raw_value))
        self.right_sensitivity_label_var.set(f"{snapped:.2f}x")

    def _reset_sensitivity(self) -> None:
        self.left_sensitivity_var.set(DEFAULT_SENSITIVITY)
        self.right_sensitivity_var.set(DEFAULT_SENSITIVITY)
        self.left_sensitivity_label_var.set(f"{DEFAULT_SENSITIVITY:.2f}x")
        self.right_sensitivity_label_var.set(f"{DEFAULT_SENSITIVITY:.2f}x")

    def _trigger_threshold(self) -> int:
        try:
            value = int(self.threshold_var.get())
            if 3 <= value <= 400:
                self._last_threshold = value
        except ValueError:
            pass
        return self._last_threshold

    def refresh_ports(self, preferred: str | None = None) -> None:
        ports = list(list_ports.comports())
        self.port_labels = {}
        for port in ports:
            description = port.description or "串口设备"
            self.port_labels[f"{port.device} — {description}"] = port.device
        labels = list(self.port_labels)
        self.port_combo["values"] = labels

        chosen = None
        if preferred:
            chosen = next((label for label, device in self.port_labels.items() if device.upper() == preferred.upper()), None)
        if chosen is None:
            arduino_ports = [
                label for label, port in zip(labels, ports)
                if port.vid == ARDUINO_VID and (port.pid == ARDUINO_UNO_R4_WIFI_PID or "Arduino" in (port.description or ""))
            ]
            if len(arduino_ports) == 1:
                chosen = arduino_ports[0]
            elif len(labels) == 1:
                chosen = labels[0]
        if chosen is None and labels:
            chosen = labels[0]
        self.port_var.set(chosen or "")
        self.connect_button.configure(state="normal" if labels else "disabled")
        if not labels and self.status_var.get() == "未连接":
            self.status_var.set("未发现串口")

    def connect(self) -> None:
        label = self.port_var.get()
        port_name = self.port_labels.get(label)
        if not port_name:
            messagebox.showwarning("未选择串口", "先连接 Arduino，并选择它对应的 COM 口。", parent=self.root)
            return
        try:
            import vgamepad as vg

            gamepad = vg.VX360Gamepad()
            reset_gamepad(gamepad)
        except Exception as error:
            messagebox.showerror(
                "虚拟手柄驱动不可用",
                "Windows 没有连接到 ViGEmBus 虚拟手柄驱动。请先安装随程序提供的 ViGEmBus；如果刚安装过，请按提示重启电脑。\n\n"
                f"详细信息：{error}",
                parent=self.root,
            )
            return

        self.vgamepad = vg
        self.gamepad = gamepad
        self.current_port = port_name
        self.stop_event = threading.Event()
        self.pending_error = None
        self.status_var.set(f"正在连接 {port_name}…")
        self.connect_button.configure(state="disabled")
        self.refresh_button.configure(state="disabled")
        self.disconnect_button.configure(state="normal")
        self.reader_thread = threading.Thread(
            target=self._read_serial,
            args=(port_name, self.stop_event),
            name="ArduinoSerialReader",
            daemon=True,
        )
        self.reader_thread.start()

    def _read_serial(self, port_name: str, stop_event: threading.Event) -> None:
        ever_connected = False
        try:
            while not stop_event.is_set():
                reopen_after_timeout = False
                try:
                    with serial.Serial(port_name, BAUD_RATE, timeout=0.05) as port:
                        ever_connected = True
                        port.reset_input_buffer()
                        buffer = bytearray()
                        last_valid_frame = time.monotonic()
                        last_any_bytes = last_valid_frame
                        fps_window_start = last_valid_frame
                        fps_frames = 0
                        timeout_reported = False
                        self.events.put(("connected", port_name))
                        while not stop_event.is_set():
                            waiting = port.in_waiting
                            chunk = port.read(min(4096, waiting) if waiting > 0 else 1)
                            now = time.monotonic()
                            if chunk:
                                last_any_bytes = now
                                buffer.extend(chunk)
                                if len(buffer) > MAX_BUFFER_BYTES:
                                    del buffer[:-MAX_BUFFER_BYTES]
                                latest_parsed = None
                                while True:
                                    nl = buffer.find(b"\n")
                                    if nl == -1:
                                        break
                                    line = bytes(buffer[:nl])
                                    del buffer[: nl + 1]
                                    parsed = parse_frame(line)
                                    if parsed is not None:
                                        latest_parsed = parsed
                                        fps_frames += 1
                                if latest_parsed is not None:
                                    self.events.put(("frame", latest_parsed))
                                    last_valid_frame = now
                                    timeout_reported = False
                            if now - fps_window_start >= 1.0:
                                elapsed = now - fps_window_start
                                if fps_frames > 0:
                                    self.events.put(("fps", round(fps_frames / elapsed)))
                                fps_window_start = now
                                fps_frames = 0
                            if now - last_valid_frame > REOPEN_ON_TIMEOUT_SECONDS:
                                # 持续超时无有效数据，主动关闭并重开串口触发恢复。
                                reopen_after_timeout = True
                                self.events.put(("reconnecting", port_name))
                                break
                            if now - last_valid_frame > FRAME_TIMEOUT_SECONDS and not timeout_reported:
                                reason = "无字节" if (now - last_any_bytes > FRAME_TIMEOUT_SECONDS) else "错帧"
                                self.events.put(("timeout", reason))
                                timeout_reported = True
                except (serial.SerialException, OSError) as error:
                    if stop_event.is_set():
                        break
                    if not ever_connected:
                        self.events.put(("error", str(error)))
                        break
                    self.events.put(("reconnecting", port_name))
                    if stop_event.wait(RECONNECT_INTERVAL_SECONDS):
                        break
                if reopen_after_timeout and stop_event.wait(0.5):
                    break
        finally:
            self.events.put(("closed", None))

    def disconnect(self) -> None:
        if self.stop_event:
            self.stop_event.set()
        self._release_gamepad()
        self.status_var.set("正在断开串口…")
        self.disconnect_button.configure(state="disabled")
        self.connect_button.configure(state="disabled")

    def _release_gamepad(self) -> None:
        self._center_gamepad()
        self.gamepad = None
        self.vgamepad = None

    def _center_gamepad(self) -> None:
        if self.gamepad is not None:
            try:
                reset_gamepad(self.gamepad)
            except Exception:
                pass
        self.axes_var.set("左摇杆  X: 0   Y: 0       右摇杆  X: 0   Y: 0")
        self.buttons_var.set("A：松开   B：松开   X：松开   Y：松开")
        self.extra_buttons_var.set("LT：松开   L3：松开   R3：松开")
        self.trigger_status_var.set("距离：无数据    RT：0%")

    def _poll_events(self) -> None:
        latest_frame = None
        try:
            while True:
                event, value = self.events.get_nowait()
                if event == "connected":
                    self.status_var.set(f"已连接 {value}")
                elif event == "fps":
                    if self.stop_event and not self.stop_event.is_set() and self.current_port:
                        if self.status_var.get().startswith("已连接"):
                            self.status_var.set(f"已连接 {self.current_port} · {value} Hz")
                elif event == "frame":
                    # 同一轮询周期只保留最新帧，避免 UI 卡顿或切屏时积压旧帧导致操作滞后。
                    latest_frame = value
                elif event == "timeout":
                    latest_frame = None
                    self._center_gamepad()
                    if self.stop_event and not self.stop_event.is_set():
                        suffix = f"（{value}）" if value else ""
                        self.status_var.set(f"串口数据超时{suffix}，手柄已回中")
                elif event == "reconnecting":
                    latest_frame = None
                    self._center_gamepad()
                    if self.stop_event and not self.stop_event.is_set():
                        self.status_var.set(f"串口断开，正在重连 {value}…")
                elif event == "error":
                    latest_frame = None
                    self.pending_error = self._friendly_serial_error(value)
                    self.disconnect()
                elif event == "closed":
                    latest_frame = None
                    self._release_gamepad()
                    self.stop_event = None
                    self.reader_thread = None
                    self.connect_button.configure(state="normal" if self.port_labels else "disabled")
                    self.refresh_button.configure(state="normal")
                    self.disconnect_button.configure(state="disabled")
                    if self.pending_error:
                        messagebox.showerror("连接失败", self.pending_error, parent=self.root)
                        self.status_var.set("连接失败")
                        self.pending_error = None
                    elif self.status_var.get().startswith("正在断开"):
                        self.status_var.set("未连接")
        except queue.Empty:
            pass

        if latest_frame is not None and self.gamepad is not None:
            try:
                apply_frame(
                    self.gamepad,
                    self.vgamepad,
                    latest_frame,
                    self.invert_left_y_var.get(),
                    self.invert_right_y_var.get(),
                    self.invert_left_x_var.get(),
                    self.invert_right_x_var.get(),
                    self._trigger_threshold(),
                    self._clamp_sensitivity(self.left_sensitivity_var.get()),
                    self._clamp_sensitivity(self.right_sensitivity_var.get()),
                )
                distance = f"{latest_frame.distance_cm} cm" if latest_frame.distance_cm is not None else "无数据"
                pressure = round(trigger_value(latest_frame.distance_cm, self._trigger_threshold()) * 100)
                self.trigger_status_var.set(f"距离：{distance}    RT：{pressure}%")
                j1x, j1y, j2x, j2y = latest_frame.axes
                self.axes_var.set(f"左摇杆  X: {j1x:>5}   Y: {j1y:>5}       右摇杆  X: {j2x:>5}   Y: {j2y:>5}")
                labels = ["按下" if pressed else "松开" for pressed in latest_frame.buttons]
                lt_label = "按下" if latest_frame.left_trigger else "松开"
                l3_label = "按下" if latest_frame.stick_buttons[0] else "松开"
                r3_label = "按下" if latest_frame.stick_buttons[1] else "松开"
                self.buttons_var.set(f"A：{labels[0]}   B：{labels[1]}   X：{labels[2]}   Y：{labels[3]}")
                self.extra_buttons_var.set(f"LT：{lt_label}   L3：{l3_label}   R3：{r3_label}")
                if self.status_var.get().startswith(("串口数据超时", "串口断开")):
                    self.status_var.set(f"已连接 {self.current_port}")
            except Exception as error:
                self.pending_error = f"更新虚拟手柄失败：{error}"
                self.disconnect()

        self.root.after(POLL_INTERVAL_MS, self._poll_events)

    @staticmethod
    def _friendly_serial_error(error: str) -> str:
        if "PermissionError" in error or "Access is denied" in error or "拒绝访问" in error:
            return "串口无法打开，可能正被 VOFA、Arduino 串口监视器或另一个桥接程序占用。关闭它们后再试。\n\n" + error
        return "无法读取 Arduino 串口。请检查 USB 连接、COM 口和 115200 波特率。\n\n" + error

    def close(self) -> None:
        if self.stop_event:
            self.stop_event.set()
        self._release_gamepad()
        self.root.destroy()


def main() -> None:
    parser = argparse.ArgumentParser(description="Connect Arduino inputs to a virtual Xbox 360 gamepad.")
    parser.add_argument("--port", help="Optionally preselect an Arduino COM port, e.g. COM3")
    parser.add_argument("--invert-left-x", action=argparse.BooleanOptionalAction, default=True, help="Invert the left X axis (default: enabled)")
    parser.add_argument("--invert-right-x", action=argparse.BooleanOptionalAction, default=True, help="Invert the right X axis (default: enabled)")
    parser.add_argument("--invert-left-y", action=argparse.BooleanOptionalAction, default=True, help="Invert the left Y axis (default: enabled)")
    parser.add_argument("--invert-right-y", action=argparse.BooleanOptionalAction, default=True, help="Invert the right Y axis (default: enabled)")
    parser.add_argument("--left-sensitivity", type=float, default=DEFAULT_SENSITIVITY, help="Left stick sensitivity multiplier (0.2-2.5, default 1.0)")
    parser.add_argument("--right-sensitivity", type=float, default=DEFAULT_SENSITIVITY, help="Right stick sensitivity multiplier (0.2-2.5, default 1.0)")
    args = parser.parse_args()

    root = tk.Tk()
    ControllerApp(
        root,
        args.port,
        args.invert_left_y,
        args.invert_right_y,
        args.invert_left_x,
        args.invert_right_x,
        args.left_sensitivity,
        args.right_sensitivity,
    )
    root.mainloop()


if __name__ == "__main__":
    main()

# by codex
