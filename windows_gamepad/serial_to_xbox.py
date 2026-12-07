"""Read Arduino joystick and face-button states into a virtual Xbox 360 pad."""

from __future__ import annotations

import argparse
import time

import serial
import vgamepad as vg

from gamepad_core import DEFAULT_TRIGGER_THRESHOLD_CM, parse_frame, trigger_value


BAUD_RATE = 115200
FRAME_TIMEOUT_SECONDS = 0.5
AXIS_LIMIT = 1000
BUTTONS = (
    vg.XUSB_BUTTON.XUSB_GAMEPAD_A,
    vg.XUSB_BUTTON.XUSB_GAMEPAD_B,
    vg.XUSB_BUTTON.XUSB_GAMEPAD_X,
    vg.XUSB_BUTTON.XUSB_GAMEPAD_Y,
)
STICK_BUTTONS = (
    vg.XUSB_BUTTON.XUSB_GAMEPAD_LEFT_THUMB,
    vg.XUSB_BUTTON.XUSB_GAMEPAD_RIGHT_THUMB,
)


def normalized(value: int, invert: bool) -> float:
    result = value / AXIS_LIMIT
    return -result if invert else result


def main() -> None:
    parser = argparse.ArgumentParser(description="Map the Arduino's two joysticks to a virtual Xbox 360 gamepad.")
    parser.add_argument("port", help="Arduino serial port, for example COM5")
    parser.add_argument("--invert-left-x", action=argparse.BooleanOptionalAction, default=True, help="Invert the left stick X axis (default: enabled)")
    parser.add_argument("--invert-right-x", action=argparse.BooleanOptionalAction, default=True, help="Invert the right stick X axis (default: enabled)")
    parser.add_argument("--invert-left-y", action=argparse.BooleanOptionalAction, default=True, help="Invert the left stick Y axis (default: enabled)")
    parser.add_argument("--invert-right-y", action=argparse.BooleanOptionalAction, default=True, help="Invert the right stick Y axis (default: enabled)")
    parser.add_argument("--trigger-threshold", type=int, default=DEFAULT_TRIGGER_THRESHOLD_CM, choices=range(3, 401), metavar="CM", help=f"Distance in cm at which RT starts (3-400, default {DEFAULT_TRIGGER_THRESHOLD_CM})")
    args = parser.parse_args()

    gamepad = vg.VX360Gamepad()
    gamepad.reset()
    gamepad.update()
    print(f"Virtual Xbox 360 controller created. Reading {args.port} at {BAUD_RATE} baud; press Ctrl+C to stop.")

    last_valid_frame = time.monotonic()
    centered_after_timeout = False
    try:
        with serial.Serial(args.port, BAUD_RATE, timeout=0.1) as port:
            while True:
                frame = parse_frame(port.readline(256))
                now = time.monotonic()
                if frame is not None:
                    axes, button_states = frame.axes, frame.buttons
                    j1x, j1y, j2x, j2y = axes
                    gamepad.left_joystick_float(
                        x_value_float=normalized(j1x, args.invert_left_x),
                        y_value_float=normalized(j1y, args.invert_left_y),
                    )
                    gamepad.right_joystick_float(
                        x_value_float=normalized(j2x, args.invert_right_x),
                        y_value_float=normalized(j2y, args.invert_right_y),
                    )
                    gamepad.left_trigger_float(value_float=1.0 if frame.left_trigger else 0.0)
                    gamepad.right_trigger_float(value_float=trigger_value(frame.distance_cm, args.trigger_threshold))
                    for button, pressed in zip(BUTTONS, button_states):
                        if pressed:
                            gamepad.press_button(button=button)
                        else:
                            gamepad.release_button(button=button)
                    for button, pressed in zip(STICK_BUTTONS, frame.stick_buttons):
                        if pressed:
                            gamepad.press_button(button=button)
                        else:
                            gamepad.release_button(button=button)
                    gamepad.update()
                    last_valid_frame = now
                    centered_after_timeout = False
                elif now - last_valid_frame > FRAME_TIMEOUT_SECONDS and not centered_after_timeout:
                    gamepad.left_trigger_float(value_float=0.0)
                    gamepad.right_trigger_float(value_float=0.0)
                    gamepad.left_joystick_float(x_value_float=0.0, y_value_float=0.0)
                    gamepad.right_joystick_float(x_value_float=0.0, y_value_float=0.0)
                    for button in BUTTONS + STICK_BUTTONS:
                        gamepad.release_button(button=button)
                    gamepad.update()
                    centered_after_timeout = True
    except KeyboardInterrupt:
        print("Stopping; releasing face buttons and centering virtual sticks.")
    except serial.SerialException as error:
        print(f"Serial port error on {args.port}: {error}")
    finally:
        gamepad.reset()
        gamepad.update()


if __name__ == "__main__":
    main()

# by codex
