"""Parse Arduino input frames and apply them to a virtual Xbox 360 pad."""

from __future__ import annotations

from typing import NamedTuple


AXIS_LIMIT = 1000
MIN_SENSITIVITY = 0.2
MAX_SENSITIVITY = 2.5
DEFAULT_SENSITIVITY = 1.0
MIN_VALID_DISTANCE_CM = 0
FULL_TRIGGER_DISTANCE_CM = 2
DEFAULT_TRIGGER_THRESHOLD_CM = 8
MAX_DISTANCE_CM = 400
BUTTON_NAMES = ("XUSB_GAMEPAD_A", "XUSB_GAMEPAD_B", "XUSB_GAMEPAD_X", "XUSB_GAMEPAD_Y")
STICK_BUTTON_NAMES = ("XUSB_GAMEPAD_LEFT_THUMB", "XUSB_GAMEPAD_RIGHT_THUMB")


class ControllerFrame(NamedTuple):
    axes: tuple[int, int, int, int]
    buttons: tuple[bool, bool, bool, bool]
    distance_cm: int | None = None
    left_trigger: bool = False
    stick_buttons: tuple[bool, bool] = (False, False)


def parse_frame(line: bytes) -> ControllerFrame | None:
    """Parse either compact 'P:...' frames or legacy 'joystick:...' FireWater frames."""
    try:
        text = line.decode("ascii", errors="ignore").strip()
        if not text:
            return None

        compact_idx = text.rfind("P:")
        if compact_idx != -1:
            values = [int(value) for value in text[compact_idx + 2 :].split(",")]
            if len(values) < 7:
                return None
            axes = tuple(max(-AXIS_LIMIT, min(AXIS_LIMIT, value)) for value in values[:4])
            mask = values[4]
            buttons = (
                bool(mask & 1),
                bool(mask & 2),
                bool(mask & 4),
                bool(mask & 8),
            )
            stick_buttons = (
                bool(mask & 16),
                bool(mask & 32),
            )
            distance = values[5] if MIN_VALID_DISTANCE_CM <= values[5] <= MAX_DISTANCE_CM else None
            left_trigger = values[6] == 1
            return ControllerFrame(axes, buttons, distance, left_trigger, stick_buttons)

        vofa_idx = text.rfind("joystick:")
        if vofa_idx != -1:
            text = text[vofa_idx + len("joystick:") :]
        values = [int(value) for value in text.split(",")]
        if len(values) < 14:
            return None
        axes = tuple(max(-AXIS_LIMIT, min(AXIS_LIMIT, value)) for value in values[:4])
        stick_buttons = (values[4] == 1, values[5] == 1)
        buttons = tuple(value == 1 for value in values[10:14])
        distance = values[14] if len(values) > 14 and MIN_VALID_DISTANCE_CM <= values[14] <= MAX_DISTANCE_CM else None
        left_trigger = len(values) > 16 and values[16] == 1
        return ControllerFrame(axes, buttons, distance, left_trigger, stick_buttons)
    except ValueError:
        return None


def normalized(value: int, invert: bool = False, sensitivity: float = DEFAULT_SENSITIVITY) -> float:
    clamped_sens = max(MIN_SENSITIVITY, min(MAX_SENSITIVITY, float(sensitivity)))
    result = (max(-AXIS_LIMIT, min(AXIS_LIMIT, value)) / AXIS_LIMIT) * clamped_sens
    result = max(-1.0, min(1.0, result))
    return -result if invert else result


def trigger_value(distance_cm: int | None, threshold_cm: int = DEFAULT_TRIGGER_THRESHOLD_CM) -> float:
    """Map distance to RT: <=2 cm is 100%, >=threshold_cm (default 8 cm) is 0%, invalid releases it."""
    if distance_cm is None or not MIN_VALID_DISTANCE_CM <= distance_cm <= MAX_DISTANCE_CM:
        return 0.0
    if distance_cm <= FULL_TRIGGER_DISTANCE_CM:
        return 1.0
    threshold_cm = max(FULL_TRIGGER_DISTANCE_CM + 1, min(MAX_DISTANCE_CM, threshold_cm))
    if distance_cm >= threshold_cm:
        return 0.0
    return (threshold_cm - distance_cm) / (threshold_cm - FULL_TRIGGER_DISTANCE_CM)


def apply_frame(
    gamepad,
    vgamepad,
    frame: ControllerFrame,
    invert_left_y=True,
    invert_right_y=True,
    invert_left_x=True,
    invert_right_x=True,
    trigger_threshold_cm=DEFAULT_TRIGGER_THRESHOLD_CM,
    left_sensitivity: float = DEFAULT_SENSITIVITY,
    right_sensitivity: float = DEFAULT_SENSITIVITY,
) -> None:
    j1x, j1y, j2x, j2y = frame.axes
    gamepad.left_joystick_float(
        x_value_float=normalized(j1x, invert_left_x, left_sensitivity),
        y_value_float=normalized(j1y, invert_left_y, left_sensitivity),
    )
    gamepad.right_joystick_float(
        x_value_float=normalized(j2x, invert_right_x, right_sensitivity),
        y_value_float=normalized(j2y, invert_right_y, right_sensitivity),
    )
    gamepad.left_trigger_float(value_float=1.0 if frame.left_trigger else 0.0)
    gamepad.right_trigger_float(value_float=trigger_value(frame.distance_cm, trigger_threshold_cm))
    for button_name, pressed in zip(BUTTON_NAMES, frame.buttons):
        button = getattr(vgamepad.XUSB_BUTTON, button_name)
        if pressed:
            gamepad.press_button(button=button)
        else:
            gamepad.release_button(button=button)
    for button_name, pressed in zip(STICK_BUTTON_NAMES, frame.stick_buttons):
        button = getattr(vgamepad.XUSB_BUTTON, button_name)
        if pressed:
            gamepad.press_button(button=button)
        else:
            gamepad.release_button(button=button)
    gamepad.update()


def reset_gamepad(gamepad) -> None:
    gamepad.reset()
    gamepad.update()

# by codex
