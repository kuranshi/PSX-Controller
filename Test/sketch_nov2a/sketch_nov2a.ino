/*
  UNO R4 双 PS2 摇杆 + A/B/X/Y 四按键 + SSD1306 OLED 状态显示
  OLED 依赖 Adafruit SSD1306、Adafruit GFX，库管理器安装时同时安装依赖库。

  接线：       摇杆 1       摇杆 2
  X / VRx       A2            A3
  Y / VRy       A1            A0
  Z / SW        D2 (L3)       D3 (R3)
  VCC / +5V     5V            5V
  GND           GND           GND（两个模块与开发板共地）
  Z 是按压开关，不是第三个模拟轴；按下时接地，程序输出 Z=1。
  新增按键：A -> D4，B -> D5，X -> D6，Y -> D7，另一端均接 GND。
  按键逻辑独立放在 Buttons.h / Buttons.cpp，20ms 消抖，支持同时按下。
  OLED：SDA -> A4，SCL -> A5，GND 共地，VCC 按模块额定电压连接。
  ControllerDisplay.h / .cpp 独立负责显示，默认依次探测 0x3C、0x3D。
  HC-SR04：VCC -> 5V，GND 共地，Trig -> D9，Echo -> D8（外部中断）。

  使用：选择实际 UNO R4 型号上传，串口监视器设为 115200。
  上电或复位时松开两个摇杆，程序在约 160ms 内自动校准四个轴的中心。
  如校准时碰动摇杆，请松手后按开发板 RESET 重新校准。
  rawX/rawY 是 0～1023 原始值；X/Y 是 -1000～1000 处理值。
  默认原始值增大为正方向，实际左右/上下方向取决于模块安装方向。
  默认输出 VOFA FireWater 数据：joystick:0,0,0,0,0,1,512,510,509,513,0,0,0,0,-1,0
  VOFA 中选择串口和 FireWater 协议，添加波形图并绑定 Y 轴通道。
  通道 0～3：J1 X、J1 Y、J2 X、J2 Y（-1000～1000）。
  通道 4～5：J1 Z、J2 Z（按下为 1，松开为 0）。
  通道 6～9：J1 rawX、J1 rawY、J2 rawX、J2 rawY（0～1023）。
  通道 10～13：A、B、X、Y 四个按键（按下为 1，松开为 0）。
  通道 14～15：超声波距离（cm，无效 -1）、刹车状态（0/1）。
  VOFA_OUTPUT 改为 false 可恢复原来的 J1/J2 带标签文字输出。
  本程序仅采集并输出串口数据，后续可再接入电脑端手柄映射。

*/

#include <Arduino.h>
#if defined(ARDUINO_ARCH_RENESAS)
#include <WDT.h>
#endif
#include <stdio.h>
#include <string.h>
#include "Buttons.h"
#include "ControllerDisplay.h"
#include "Ultrasonic.h"

// 输出格式：
// 0 = 紧凑游戏手柄帧（默认，体积缩小 ~70%，最稳、最低延迟，专供 Windows 虚拟手柄）
// 1 = VOFA FireWater 17 通道帧（需用 VOFA 绘图时改 1，Windows 程序同样兼容）
// 2 = 串口助手可读文字
const uint8_t SERIAL_OUTPUT_MODE = 0;
// 死机排查：改为 false 并重新上传，可完全跳过 OLED/I2C 初始化和刷新。
const bool OLED_ENABLED = true;

// ====================【灵敏度调节】====================
// 死区：以校准中心为基准，正负两侧各忽略这么多个 ADC 单位。
// 调大（如 60）可减少回中漂移；调小（如 20）可响应更轻的推动。
// 范围 0～511；实际值应小于中心到任一端点的距离。
const int J1_DEADZONE = 40;
const int J2_DEADZONE = 40;

// 输出增益：死区外归一化后乘此值，输出始终限制在 -1000～1000。
// 1.0 为默认；1.5 更灵敏且会提早到满量程；0.7 更缓和且满推约为 700。
// 请使用正数。示例：只让第二个摇杆更灵敏，把 J2_GAIN 改为 1.5f。
const float J1_GAIN = 1.0f;
const float J2_GAIN = 1.0f;

// 轴互换：设为 true 时将摇杆的 X 轴和 Y 轴对调（X 变成 Y，Y 变成 X），
// 串口输出与 OLED 显示会同步生效。
const bool J1_SWAP_XY = false;
const bool J2_SWAP_XY = false;

// 轴反向：对应方向与预期相反时，把 false 改为 true。
// 已按当前 OLED（INVERT_DISPLAY_X=true）与 Windows 默认四轴反转同步对齐八个方向。
const bool J1_INVERT_X = true;
const bool J1_INVERT_Y = true;
const bool J2_INVERT_X = false;
const bool J2_INVERT_Y = false;
// =====================================================

const int ADC_MAX = 1023;
const int ADC_NOMINAL_CENTER = 512;
const int CALIBRATION_CENTER_MIN = 250;
const int CALIBRATION_CENTER_MAX = 770;
const int AXIS_MAX = 1000;
const unsigned long SAMPLE_INTERVAL_MS = 5;
const unsigned long REPORT_INTERVAL_MS = 25;   // 40Hz 上报；紧凑帧仅 ~20 字节，串口占用 < 10%。
const unsigned long DEBOUNCE_MS = 20;
const int CALIBRATION_SAMPLES = 32;
// UNO R4 WiFi 使用 write_raw() 硬件移位寄存器直发（每次最多 4 字节 ≈ 0.35ms），
// 彻底绕开核心库 UART::write() 的 while(!tx_empty) 中断死锁风险。
const size_t WIFI_SERIAL_CHUNK_BYTES = 4;
const uint32_t WATCHDOG_TIMEOUT_MS = 2500;

struct JoystickConfig {
  int xPin;
  int yPin;
  int buttonPin;
  int deadzone;
  float gain;
  bool invertX;
  bool invertY;
};

struct JoystickState {
  int centerX;
  int centerY;
  int rawX;
  int rawY;
  int x;
  int y;
  bool buttonCandidate;
  bool pressed;
  unsigned long buttonChangedAt;
};

const JoystickConfig JOYSTICKS[] = {
  {J1_SWAP_XY ? A1 : A2, J1_SWAP_XY ? A2 : A1, 2, J1_DEADZONE, J1_GAIN, J1_INVERT_X, J1_INVERT_Y},
  {J2_SWAP_XY ? A0 : A3, J2_SWAP_XY ? A3 : A0, 3, J2_DEADZONE, J2_GAIN, J2_INVERT_X, J2_INVERT_Y}
};
const size_t JOYSTICK_COUNT = sizeof(JOYSTICKS) / sizeof(JOYSTICKS[0]);
JoystickState states[JOYSTICK_COUNT] = {};
unsigned long lastSampleAt = 0;
unsigned long lastReportAt = 0;
// 单帧串口缓冲：主循环分块发送，不要求 USB 缓冲区一次装下整行。
char serialFrame[256];
size_t serialFrameLength = 0;
size_t serialFrameOffset = 0;

// 显式声明，确保 Arduino 自动生成函数原型时能识别自定义结构体。
int processAxis(int raw, int center, int deadzone, float gain, bool invert);
void sampleJoystick(const JoystickConfig &config, JoystickState &state,
                    unsigned long now);
void printCompactFrame();
void printVofaFrame();
void printTextFrame();
void sendSerialFrame(const char *frame, int length, size_t capacity);
void serviceSerialOutput();
void calibrateCenters();
void submitDisplayState();

int processAxis(int raw, int center, int deadzone, float gain, bool invert)
{
  const int offset = raw - center;
  const int distance = offset < 0 ? -offset : offset;
  if (distance <= deadzone) {
    return 0;
  }

  // 取中心到 0 与 ADC_MAX 中较短的一侧作为对称有效行程：
  // 即使摇杆供电电压低于 ADC 参考电压（如 3.3V 供电导致中心在 ~340~380），
  // 正负两侧也能保持一致的高灵敏度且推到底均可达到 ±1000。
  const int halfSpan = center < (ADC_MAX - center) ? center : (ADC_MAX - center);
  const int travel = halfSpan - deadzone;
  if (travel <= 0) {
    return 0;  // 防止异常校准中心或过大死区导致除以零。
  }
  const float scaled = (distance - deadzone) * (float)AXIS_MAX / travel * gain;
  // 先限幅再转整数，避免大增益导致整数转换越界。
  int value = scaled >= AXIS_MAX ? AXIS_MAX : (scaled > 0 ? (int)scaled : 0);
  if (offset < 0) {
    value = -value;
  }
  return invert ? -value : value;
}

void calibrateCenters()
{
  long sumsX[JOYSTICK_COUNT] = {};
  long sumsY[JOYSTICK_COUNT] = {};
  for (int sample = 0; sample < CALIBRATION_SAMPLES; ++sample) {
    for (size_t i = 0; i < JOYSTICK_COUNT; ++i) {
      sumsX[i] += analogRead(JOYSTICKS[i].xPin);
      sumsY[i] += analogRead(JOYSTICKS[i].yPin);
    }
    delay(SAMPLE_INTERVAL_MS);  // 仅启动校准阶段等待，正常采集使用 millis()。
  }
  for (size_t i = 0; i < JOYSTICK_COUNT; ++i) {
    const int avgX = (sumsX[i] + CALIBRATION_SAMPLES / 2) / CALIBRATION_SAMPLES;
    const int avgY = (sumsY[i] + CALIBRATION_SAMPLES / 2) / CALIBRATION_SAMPLES;
    // 若上电或看门狗自动复位瞬间摇杆正被推动导致中心明显偏离，回退到理论中心 512。
    states[i].centerX = (avgX >= CALIBRATION_CENTER_MIN && avgX <= CALIBRATION_CENTER_MAX)
                        ? avgX : ADC_NOMINAL_CENTER;
    states[i].centerY = (avgY >= CALIBRATION_CENTER_MIN && avgY <= CALIBRATION_CENTER_MAX)
                        ? avgY : ADC_NOMINAL_CENTER;
  }
}

void sampleJoystick(const JoystickConfig &config, JoystickState &state,
                    unsigned long now)
{
  state.rawX = analogRead(config.xPin);
  state.rawY = analogRead(config.yPin);
  state.x = processAxis(state.rawX, state.centerX, config.deadzone,
                        config.gain, config.invertX);
  state.y = processAxis(state.rawY, state.centerY, config.deadzone,
                        config.gain, config.invertY);

  // 两个按钮各自消抖，不阻塞轴采集，也不抢占摇杆方向输入。
  const bool reading = digitalRead(config.buttonPin) == LOW;
  if (reading != state.buttonCandidate) {
    state.buttonCandidate = reading;
    state.buttonChangedAt = now;
  }
  if (now - state.buttonChangedAt >= DEBOUNCE_MS) {
    state.pressed = state.buttonCandidate;
  }
}

void sendSerialFrame(const char *frame, int length, size_t capacity)
{
  // 已开始发送的帧必须先发完，避免两个采样帧拼接成一行。
  // 尚未发出任何字节时，可以直接替换为最新状态；最多保留一帧。
  if (length <= 0 || static_cast<size_t>(length) >= capacity ||
      static_cast<size_t>(length) >= sizeof(serialFrame) ||
      (serialFrameOffset > 0 && serialFrameOffset < serialFrameLength)) {
    return;
  }
  memcpy(serialFrame, frame, static_cast<size_t>(length));
  serialFrameLength = static_cast<size_t>(length);
  serialFrameOffset = 0;
}

void serviceSerialOutput()
{
  // Minima 的 bool 转换还会服务 USB 事件；仅检查一次，不循环等待连接。
  if (!Serial) {
    serialFrameLength = 0;
    serialFrameOffset = 0;
    return;
  }
  if (serialFrameOffset >= serialFrameLength) {
    return;
  }
#if defined(ARDUINO_UNOR4_WIFI) && defined(NO_USB)
  // WiFi 默认 Serial 是 UART->ESP32 USB 桥。核心库 UART::write() 依赖 TXI 中断
  // 并在 while(!tx_empty) 无超时死等，容易在中断竞争时锁死；
  // 改用 write_raw() 直接轮询硬件移位寄存器 TEND，每次仅发 4 字节（~0.35ms），
  // 物理上不会丢中断死锁，也不阻塞摇杆采样与超声波测距。
  size_t count = serialFrameLength - serialFrameOffset;
  if (count > WIFI_SERIAL_CHUNK_BYTES) {
    count = WIFI_SERIAL_CHUNK_BYTES;
  }
  const size_t sent = Serial.write_raw(
    reinterpret_cast<uint8_t *>(serialFrame + serialFrameOffset), count);
#else
  const int space = Serial.availableForWrite();
  if (space <= 0) {
    return;
  }
  size_t count = serialFrameLength - serialFrameOffset;
  if (count > 32) {
    count = 32;
  }
  if (count > static_cast<size_t>(space)) {
    count = static_cast<size_t>(space);
  }
  const size_t sent = Serial.write(
    reinterpret_cast<const uint8_t *>(serialFrame + serialFrameOffset), count);
#endif
  serialFrameOffset += sent;
  if (serialFrameOffset >= serialFrameLength) {
    serialFrameLength = 0;
    serialFrameOffset = 0;
  }
}

void printCompactFrame()
{
  // 超紧凑手柄帧：P:j1x,j1y,j2x,j2y,btn_mask,dist_cm,lt\n（仅约 16~32 字节）
  // btn_mask 位定义：bit0=A, bit1=B, bit2=X, bit3=Y, bit4=L3, bit5=R3。
  const uint8_t buttonMask =
    (Buttons::isPressed(Buttons::A) ? 1u : 0u) |
    (Buttons::isPressed(Buttons::B) ? 2u : 0u) |
    (Buttons::isPressed(Buttons::X) ? 4u : 0u) |
    (Buttons::isPressed(Buttons::Y) ? 8u : 0u) |
    (states[0].pressed ? 16u : 0u) |
    (states[1].pressed ? 32u : 0u);
  char frame[64];
  const int length = snprintf(frame, sizeof(frame),
    "P:%d,%d,%d,%d,%u,%d,%d\n",
    states[0].x, states[0].y, states[1].x, states[1].y,
    static_cast<unsigned int>(buttonMask),
    Ultrasonic::distanceCm(),
    Buttons::isPressed(Buttons::LT) ? 1 : 0);
  sendSerialFrame(frame, length, sizeof(frame));
}

void printVofaFrame()
{
  // 原 16 通道顺序不变，末尾追加通道 16：D13 左扳机 LT（0/1）。
  char frame[256];
  const int length = snprintf(frame, sizeof(frame),
    "joystick:%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\r\n",
    states[0].x, states[0].y, states[1].x, states[1].y,
    states[0].pressed ? 1 : 0, states[1].pressed ? 1 : 0,
    states[0].rawX, states[0].rawY, states[1].rawX, states[1].rawY,
    Buttons::isPressed(Buttons::A) ? 1 : 0,
    Buttons::isPressed(Buttons::B) ? 1 : 0,
    Buttons::isPressed(Buttons::X) ? 1 : 0,
    Buttons::isPressed(Buttons::Y) ? 1 : 0,
    Ultrasonic::distanceCm(), Ultrasonic::brakePressed() ? 1 : 0,
    Buttons::isPressed(Buttons::LT) ? 1 : 0);
  sendSerialFrame(frame, length, sizeof(frame));
}

void printTextFrame()
{
  char frame[256];
  const int length = snprintf(frame, sizeof(frame),
    "J1 rawX=%d rawY=%d X=%d Y=%d Z=%d | "
    "J2 rawX=%d rawY=%d X=%d Y=%d Z=%d | A=%d B=%d X=%d Y=%d LT=%d | DistanceCm=%d Brake=%d\r\n",
    states[0].rawX, states[0].rawY, states[0].x, states[0].y,
    states[0].pressed ? 1 : 0,
    states[1].rawX, states[1].rawY, states[1].x, states[1].y,
    states[1].pressed ? 1 : 0,
    Buttons::isPressed(Buttons::A) ? 1 : 0,
    Buttons::isPressed(Buttons::B) ? 1 : 0,
    Buttons::isPressed(Buttons::X) ? 1 : 0,
    Buttons::isPressed(Buttons::Y) ? 1 : 0,
    Buttons::isPressed(Buttons::LT) ? 1 : 0,
    Ultrasonic::distanceCm(), Ultrasonic::brakePressed() ? 1 : 0);
  sendSerialFrame(frame, length, sizeof(frame));
}

void submitDisplayState()
{
  const ControllerDisplay::Snapshot snapshot = {
    states[0].x, states[0].y, states[1].x, states[1].y,
    states[0].pressed, states[1].pressed, Buttons::isPressed(Buttons::LT),
    Buttons::isPressed(Buttons::A), Buttons::isPressed(Buttons::B),
    Buttons::isPressed(Buttons::X), Buttons::isPressed(Buttons::Y),
    Ultrasonic::distanceCm()
  };
  ControllerDisplay::submit(snapshot);
}

void setup()
{
  Serial.begin(115200);
#if defined(ARDUINO_UNOR4_WIFI) && defined(NO_USB)
  // 预热一次标准写并等待硬件移位完成，确保 SCI 发送器使能后再由 loop() 使用 write_raw()。
  uint8_t warmup = '\n';
  Serial.write(&warmup, 1);
  Serial.flush();
#elif !defined(NO_USB)
  // 仅原生 USB 目标：允许未拉高 DTR 的串口助手接收数据。
  (void)Serial.dtr();
#endif
  // 不使用 while(!Serial)，不开串口也能操作手柄与 OLED。
  // 不等待串口连接，保证未打开监视器时程序也能正常采集。
  analogReadResolution(10);
  for (size_t i = 0; i < JOYSTICK_COUNT; ++i) {
    pinMode(JOYSTICKS[i].xPin, INPUT);
    pinMode(JOYSTICKS[i].yPin, INPUT);
    pinMode(JOYSTICKS[i].buttonPin, INPUT_PULLUP);
  }

  calibrateCenters();
  // OLED 不存在或初始化失败时不阻塞等待，不向 FireWater 数据插入提示文字。
  if (OLED_ENABLED) {
    ControllerDisplay::begin();
  }
  Buttons::begin();
  Ultrasonic::begin();
  const unsigned long now = millis();
  for (size_t i = 0; i < JOYSTICK_COUNT; ++i) {
    sampleJoystick(JOYSTICKS[i], states[i], now);
  }
  lastSampleAt = now;
  lastReportAt = now;
  submitDisplayState();
#if defined(ARDUINO_ARCH_RENESAS)
  // 启用硬件看门狗：若因外部干扰或底层驱动异常导致主循环卡死，约 2.5 秒后自动复位恢复。
  WDT.begin(WATCHDOG_TIMEOUT_MS);
#endif
}

void loop()
{
#if defined(ARDUINO_ARCH_RENESAS)
  WDT.refresh();
#endif
  Ultrasonic::update();
  const unsigned long now = millis();
  // 无符号时间差也能正确处理 millis() 计数回绕。
  if (now - lastSampleAt >= SAMPLE_INTERVAL_MS) {
    lastSampleAt = now;
    for (size_t i = 0; i < JOYSTICK_COUNT; ++i) {
      sampleJoystick(JOYSTICKS[i], states[i], now);
    }
    Buttons::update(now);
    submitDisplayState();
  }

  if (now - lastReportAt >= REPORT_INTERVAL_MS) {
    lastReportAt = now;
    if (SERIAL_OUTPUT_MODE == 0) {
      printCompactFrame();
    } else if (SERIAL_OUTPUT_MODE == 1) {
      printVofaFrame();
    } else {
      printTextFrame();
    }
  }
  serviceSerialOutput();
  if (OLED_ENABLED) {
    ControllerDisplay::update(millis());
  }
}
