#include "ControllerDisplay.h"

#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Wire.h>
#include <stdio.h>

namespace ControllerDisplay {
namespace {

// ====================【OLED 配置】====================
// SSD1306 128x64 四针 I2C 模块：SDA -> A4，SCL -> A5，GND 共地。
// VCC 请按模块标注供电。按顺序尝试以下两个常见的 7 位地址。
const uint8_t OLED_ADDRESSES[] = {0x3C, 0x3D};
// 安装方向：0 = 正常，2 = 旋转 180 度（倒装）。本布局使用横屏方向 0 或 2。
const uint8_t OLED_ROTATION = 0;
// OLED 仅显示层水平轴反转（不影响串口数据与 Windows 手柄方向）。
const bool INVERT_DISPLAY_X = true;
const unsigned long REFRESH_INTERVAL_MS = 150;       // 输入变化时约 6.5 帧/秒，给串口充足余量。
const unsigned long IDLE_REFRESH_INTERVAL_MS = 1000; // 输入无变化时每秒保活刷新 1 次，降低 I2C 负载。
const unsigned long RECONNECT_INTERVAL_MS = 2000;    // I2C 异常离线后初始每 2 秒重试一次。
const unsigned long RECONNECT_BACKOFF_MS = 5000;     // 连续重连失败后退避至 5 秒，避免反复初始化拖慢串口。
const uint8_t MAX_TX_FAILURES = 3;                   // 连续 3 次传输失败才重建总线，忽略单次偶发毛刺。
const uint32_t I2C_CLOCK_HZ = 100000;                // 杜邦线接线优先使用标准速率。
const unsigned int I2C_TIMEOUT_US = 5000;            // 100kHz 下 16 字节约 1.6ms，5ms 超时避免重连卡顿串口。
const size_t CHUNK_BYTES = 16;
// ====================================================

const int SCREEN_WIDTH = 128;
const int SCREEN_HEIGHT = 64;
const size_t FRAME_BYTES = SCREEN_WIDTH * SCREEN_HEIGHT / 8;
Adafruit_SSD1306 screen(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1,
                       I2C_CLOCK_HZ, I2C_CLOCK_HZ);
Snapshot latest = {};
Snapshot rendered = {};
bool online = false;
bool hasFrame = false;
bool sending = false;
uint8_t address = 0;
uint8_t txFailures = 0;
uint8_t reconnectFailures = 0;
size_t offset = 0;
unsigned long lastFrameAt = 0;
unsigned long lastRetryAt = 0;

bool busIdle()
{
  // 没有其他主设备时，传输开始前 SDA/SCL 应均为高。
  // 线路被拉低时不启动下一次底层发送，避免持续撞击故障总线。
  return digitalRead(A4) == HIGH && digitalRead(A5) == HIGH;
}

bool recoverBus()
{
  // 总线关闭状态下检查并尝试释放被从机拉低的 SDA（最多发送 9 个 SCL 时钟脉冲 + STOP）。
  pinMode(A4, INPUT_PULLUP);
  pinMode(A5, INPUT_PULLUP);
  delayMicroseconds(10);
  if (busIdle()) {
    return true;
  }

  pinMode(A5, OUTPUT);
  for (uint8_t pulse = 0; pulse < 9 && digitalRead(A4) == LOW; ++pulse) {
    digitalWrite(A5, LOW);
    delayMicroseconds(10);
    digitalWrite(A5, HIGH);
    delayMicroseconds(10);
  }

  // 发送 STOP 条件：SCL 高电平时让 SDA 由低变高。
  pinMode(A4, OUTPUT);
  digitalWrite(A4, LOW);
  delayMicroseconds(10);
  digitalWrite(A5, HIGH);
  delayMicroseconds(10);
  pinMode(A4, INPUT_PULLUP);
  pinMode(A5, INPUT_PULLUP);
  delayMicroseconds(10);
  return busIdle();
}

void stopDisplay(unsigned long now)
{
  online = false;
  sending = false;
  hasFrame = false;
  lastRetryAt = now;
  Wire.end();  // 关闭显示总线及其中断；后续由 update() 按周期非阻塞重试恢复。
}

bool snapshotEquals(const Snapshot &a, const Snapshot &b)
{
  return a.leftX == b.leftX && a.leftY == b.leftY &&
         a.rightX == b.rightX && a.rightY == b.rightY &&
         a.l3 == b.l3 && a.r3 == b.r3 && a.lt == b.lt &&
         a.a == b.a && a.b == b.b && a.x == b.x && a.y == b.y &&
         a.distanceCm == b.distanceCm;
}

int clampAxis(int value)
{
  return value < -1000 ? -1000 : (value > 1000 ? 1000 : value);
}

void drawStick(int origin, const char *label, int x, int y)
{
  x = clampAxis(INVERT_DISPLAY_X ? -x : x);
  y = clampAxis(y);
  screen.setTextColor(SSD1306_WHITE);
  screen.setCursor(origin, 0);
  screen.print(label);

  // 25x25 位置框；圆点半径 2，满推时仍留在边框内。
  screen.drawRect(origin + 1, 11, 25, 25, SSD1306_WHITE);
  screen.drawFastHLine(origin + 11, 23, 5, SSD1306_WHITE);
  screen.drawFastVLine(origin + 13, 21, 5, SSD1306_WHITE);
  screen.fillCircle(origin + 13 + x * 8 / 1000,
                    23 + y * 8 / 1000, 2, SSD1306_WHITE);

  // 固定六个字符的区域：最坏情况为 X-1000，不越过屏幕或左右分区。
  char text[7];
  snprintf(text, sizeof(text), "X%+5d", x);
  screen.setCursor(origin + 28, 12);
  screen.print(text);
  snprintf(text, sizeof(text), "Y%+5d", y);
  screen.setCursor(origin + 28, 24);
  screen.print(text);
}

void drawButton(int x, int y, int width, const char *label, bool pressed)
{
  if (pressed) {
    screen.fillRect(x, y, width, 10, SSD1306_WHITE);
    screen.setTextColor(SSD1306_BLACK);
  } else {
    screen.drawRect(x, y, width, 10, SSD1306_WHITE);
    screen.setTextColor(SSD1306_WHITE);
  }
  const int labelWidth = label[1] == '\0' ? 6 : 12;
  screen.setCursor(x + (width - labelWidth) / 2, y + 1);
  screen.print(label);
}

void drawUltrasonicBar(int distanceCm)
{
  screen.setTextColor(SSD1306_WHITE);
  screen.setCursor(0, 55);
  char text[10];
  if (distanceCm >= 0 && distanceCm <= 400) {
    snprintf(text, sizeof(text), "US:%3dcm", distanceCm);
  } else {
    snprintf(text, sizeof(text), "US: --- ");
  }
  screen.print(text);

  screen.setCursor(52, 55);
  screen.print("RT");
  screen.drawRect(66, 55, 62, 8, SSD1306_WHITE);

  // 2cm 及以内满格，8cm 及以外为空，2~8cm 线性显示。
  int fillWidth = 0;
  if (distanceCm >= 0 && distanceCm <= 2) {
    fillWidth = 58;
  } else if (distanceCm > 2 && distanceCm < 8) {
    fillWidth = (8 - distanceCm) * 58 / 6;
  }
  if (fillWidth > 0) {
    screen.fillRect(68, 57, fillWidth, 4, SSD1306_WHITE);
  }
}

void render()
{
  screen.clearDisplay();
  screen.setTextSize(1);
  screen.setTextWrap(false);
  drawStick(0, "LEFT", latest.leftX, latest.leftY);
  drawStick(64, "RIGHT", latest.rightX, latest.rightY);
  screen.drawFastHLine(0, 38, SCREEN_WIDTH, SSD1306_WHITE);
  drawButton(0, 41, 17, "A", latest.a);
  drawButton(18, 41, 17, "B", latest.b);
  drawButton(36, 41, 17, "X", latest.x);
  drawButton(54, 41, 17, "Y", latest.y);
  drawButton(72, 41, 18, "LT", latest.lt);
  drawButton(91, 41, 18, "L3", latest.l3);
  drawButton(110, 41, 18, "R3", latest.r3);
  drawUltrasonicBar(latest.distanceCm);
}

bool sendWindow()
{
  if (!busIdle()) {
    return false;
  }
  // SSD1306 水平寻址：后续数据自动从第 0 列第 0 页写到第 127 列第 7 页。
  const uint8_t commands[] = {SSD1306_COLUMNADDR, 0, SCREEN_WIDTH - 1,
                              SSD1306_PAGEADDR, 0, SCREEN_HEIGHT / 8 - 1};
  Wire.beginTransmission(address);
  const size_t controlWritten = Wire.write(static_cast<uint8_t>(0x00));
  const size_t written = Wire.write(commands, sizeof(commands));
  const uint8_t result = Wire.endTransmission();
  return controlWritten == 1 && written == sizeof(commands) && result == 0;
}

bool sendChunk()
{
  if (!busIdle()) {
    return false;
  }
  const size_t remaining = FRAME_BYTES - offset;
  const size_t count = remaining < CHUNK_BYTES ? remaining : CHUNK_BYTES;
  Wire.beginTransmission(address);
  const size_t controlWritten = Wire.write(static_cast<uint8_t>(0x40));
  const size_t written = Wire.write(screen.getBuffer() + offset, count);
  const uint8_t result = Wire.endTransmission();
  if (controlWritten != 1 || written != count || result != 0) {
    return false;
  }
  offset += count;
  sending = offset < FRAME_BYTES;
  return true;
}

bool connectDisplay(unsigned long now)
{
  online = false;
  hasFrame = false;
  sending = false;
  offset = 0;
  Wire.end();
  if (!recoverBus()) {
    lastRetryAt = now;
    return false;
  }
  Wire.begin();
  Wire.setClock(I2C_CLOCK_HZ);
  Wire.setWireTimeout(I2C_TIMEOUT_US);
  if (!busIdle()) {
    stopDisplay(now);
    return false;
  }
  bool found = false;
  for (size_t i = 0; i < sizeof(OLED_ADDRESSES) / sizeof(OLED_ADDRESSES[0]); ++i) {
    Wire.beginTransmission(OLED_ADDRESSES[i]);
    if (Wire.endTransmission() == 0) {
      address = OLED_ADDRESSES[i];
      found = true;
      break;
    }
  }
  if (!found || !screen.begin(SSD1306_SWITCHCAPVCC, address, false, false)) {
    stopDisplay(now);
    return false;
  }
  screen.setRotation(OLED_ROTATION);
  // 库的 begin() 返回值只验证缓冲区分配；另行确认屏幕仍应答。
  Wire.beginTransmission(address);
  online = Wire.endTransmission() == 0;
  if (!online) {
    if (reconnectFailures < 3) {
      ++reconnectFailures;
    }
    stopDisplay(now);
  } else {
    txFailures = 0;
    reconnectFailures = 0;
  }
  return online;
}

void handleTxFailure(unsigned long now)
{
  sending = false;
  if (++txFailures >= MAX_TX_FAILURES) {
    txFailures = 0;
    stopDisplay(now);
  }
}

}  // namespace

bool begin()
{
  return connectDisplay(millis());
}

bool available()
{
  return online;
}

void submit(const Snapshot &state)
{
  latest = state;
}

void update(unsigned long now)
{
  if (!online) {
    const unsigned long waitMs = reconnectFailures >= 3 ? RECONNECT_BACKOFF_MS : RECONNECT_INTERVAL_MS;
    if (now - lastRetryAt >= waitMs) {
      if (!connectDisplay(now) && reconnectFailures < 3) {
        ++reconnectFailures;
      }
    }
    return;
  }
  if (!sending) {
    const unsigned long elapsed = now - lastFrameAt;
    const bool dirty = !hasFrame || !snapshotEquals(latest, rendered);
    const unsigned long interval = dirty ? REFRESH_INTERVAL_MS : IDLE_REFRESH_INTERVAL_MS;
    if (hasFrame && elapsed < interval) {
      return;
    }
    // 只在上一帧发送完成后绘图；发送过程中 submit() 只更新 latest。
    rendered = latest;
    render();
    offset = 0;
    hasFrame = true;
    lastFrameAt = now;
    sending = true;
    if (!sendWindow()) {
      handleTxFailure(now);
      return;
    }
  }
  // 不调用 screen.display() 整屏阻塞发送；每次 loop 最多发 16 字节图像。
  if (!sendChunk()) {
    handleTxFailure(now);
  } else {
    txFailures = 0;
  }
}

}  // namespace ControllerDisplay
