#pragma once

// Copy to codex_status_config.h (ignored by Git), then edit. Leave MOCK_MODE true for a
// four-tile hardware/UI test that does not need Wi-Fi.
#define MOCK_MODE true
#define WIFI_SSID ""
#define WIFI_PASSWORD ""
#define DEVICE_HOSTNAME "session-sprites"
#define EVENT_PORT 8765
// Shared by the device and each ignored host/client_config.json. Use 40+ random hex characters.
#define EVENT_TOKEN ""
// Required to enable OTA. Use a unique password; OTA stays disabled if empty.
#define OTA_PASSWORD ""

// Hardware tuning. The ST7789 environment defaults to mode 3; ILI9341 to 0.
#define TFT_ROTATION 3
#define TFT_INVERT false
#define TFT_RGB_ORDER false
#define TFT_SPI_MODE CYD_DEFAULT_SPI_MODE
#define DISPLAY_BRIGHTNESS 255

// Typical XPT2046 raw bounds. Tune these on the physical board if necessary.
#define TOUCH_X_MIN 200
#define TOUCH_X_MAX 3700
#define TOUCH_Y_MIN 240
#define TOUCH_Y_MAX 3800
#define TOUCH_ROTATION_OFFSET 4
#define TOUCH_DEBUG false

#define TOUCH_LONG_PRESS_MS 800
// Keep completed and idle turns visible briefly; Codex may defer SessionEnd after /quit.
#define DONE_VISIBLE_SECONDS 15
// Sessions that disappear without SessionEnd are removed after this many quiet minutes.
#define SESSION_STALE_MINUTES 30
