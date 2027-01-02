#include <gtest/gtest.h>

#include <algorithm>

#include "../common.h"
#include "esphome/components/epaper_spi/epaper_spi_ssd1681.h"
#include "esphome/components/epaper_spi/epaper_spi_ssd1683.h"

namespace esphome::epaper_spi::testing {
// Other test files define fixtures with the same names; keep these to this file
namespace {

constexpr uint8_t CMD_DEEP_SLEEP = 0x10;
constexpr uint8_t CMD_REFRESH = 0x20;

template<typename Driver> class TestableDisplay : public Driver {
 public:
  TestableDisplay() : Driver("test", 16, 2, nullptr, 0) {}

  void install(spi::SPIDelegate *delegate, GPIOPin *busy) {
    this->delegate_ = delegate;
    this->set_dc_pin(&this->dc);
    this->set_reset_pin(&this->reset_pin);
    this->set_busy_pin(busy);
    this->set_full_update_every(5);
    this->set_auto_clear(false);
    ASSERT_TRUE(this->init_buffer_(this->buffer_length_));
  }

  /// Draw a frame that differs from the last one and run the update up to the refresh command.
  void run_to_refresh(const RecordingDelegate &bus) {
    this->buffer_[0] = ~this->buffer_[0];
    this->mark_all_drawn_();
    this->update();
    const uint32_t start = millis();
    while (!sent(bus, CMD_REFRESH) && millis() - start < 1000) {
      this->loop();
      delay(1);
    }
  }

  void loop_for(uint32_t duration_ms) {
    for (uint32_t i = 0; i != duration_ms; i++) {
      this->loop();
      delay(1);
    }
  }

  static bool sent(const RecordingDelegate &bus, uint8_t command) {
    return std::find(bus.commands.begin(), bus.commands.end(), command) != bus.commands.end();
  }

  bool is_partial() const { return this->partial_; }

  RecordingPin dc, reset_pin;
};

template<typename Driver> class EPaperNoBusyPin : public ::testing::Test {};
using Drivers = ::testing::Types<EPaperSSD1681, EPaperSSD1683>;
TYPED_TEST_SUITE(EPaperNoBusyPin, Drivers);

/// Deep sleep stops a refresh that is still running, so without a busy pin it must wait for a fixed time, for a full
/// refresh and for the partial one after it.
TYPED_TEST(EPaperNoBusyPin, DeepSleepWaitsForTheRefresh) {
  TestableDisplay<TypeParam> display;
  RecordingDelegate bus(&display.dc);
  display.install(&bus, nullptr);

  for (const bool partial : {false, true}) {
    SCOPED_TRACE(partial ? "partial" : "full");
    bus.clear();
    display.run_to_refresh(bus);
    ASSERT_TRUE(display.sent(bus, CMD_REFRESH));
    ASSERT_EQ(display.is_partial(), partial);

    display.loop_for(REFRESH_WITHOUT_BUSY_MS - 100);
    EXPECT_FALSE(display.sent(bus, CMD_DEEP_SLEEP)) << "the refresh was cut short";
    display.loop_for(200);
    EXPECT_TRUE(display.sent(bus, CMD_DEEP_SLEEP));
    EXPECT_FALSE(display.is_updating());
  }
}

/// With a busy pin the panel goes to sleep as soon as the pin clears.
TYPED_TEST(EPaperNoBusyPin, BusyPinEndsTheWait) {
  TestableDisplay<TypeParam> display;
  RecordingDelegate bus(&display.dc);
  SwitchableBusyPin busy;
  display.install(&bus, &busy);

  display.run_to_refresh(bus);
  ASSERT_TRUE(display.sent(bus, CMD_REFRESH));
  busy.busy = true;
  display.loop_for(500);
  EXPECT_FALSE(display.sent(bus, CMD_DEEP_SLEEP));
  busy.busy = false;
  display.loop_for(50);
  EXPECT_TRUE(display.sent(bus, CMD_DEEP_SLEEP));
}

}  // namespace
}  // namespace esphome::epaper_spi::testing
