#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "esphome/components/st25r_i2c/st25r_i2c.h"
#include "esphome/core/application.h"

namespace esphome::st25r_i2c::testing {

static constexpr uint8_t ADDRESS = 0x50;
static constexpr uint8_t SPACE_B_PREFIX = 0xFB;
static constexpr uint8_t FIFO_LOAD = 0x80;
static constexpr uint8_t FIFO_READ = 0x9F;
static constexpr uint8_t REGISTER_READ = 0x40;
static constexpr uint8_t IRQ_TXE_RXE = 0x18;
static constexpr uint8_t IRQ_RXE = 0x10;

// An ST25R3916 with one 4-byte UID tag in its field. Every tag answer is ready at once.
class FakeChip final : public i2c::I2CBus {
 public:
  i2c::ErrorCode write_readv(uint8_t address, const uint8_t *data, size_t size, uint8_t *out,
                             size_t out_size) override {
    EXPECT_EQ(address, ADDRESS);
    const uint8_t opcode = data[0];
    if (this->offline || (opcode == this->fail_opcode && this->fail_after-- == 0))
      return i2c::ERROR_NOT_ACKNOWLEDGED;

    if (opcode == FIFO_READ) {
      const size_t count = std::min(out_size, this->fifo_.size());
      std::copy_n(this->fifo_.begin(), count, out);
      this->fifo_.erase(this->fifo_.begin(), this->fifo_.begin() + count);
    } else if (opcode == FIFO_LOAD) {
      this->sent_.assign(data + 1, data + size);
    } else if (opcode == SPACE_B_PREFIX) {
      std::fill_n(out, out_size, 0);
    } else if (out_size != 0) {
      this->read_register_(opcode & ~REGISTER_READ, out);
    } else if (size == 1) {
      this->run_command_(opcode);
    }
    return i2c::ERROR_OK;
  }

  // Lets `after` transfers that start with `opcode` pass, then fails one
  void fail_once(uint8_t opcode, int after = 0) {
    this->fail_opcode = opcode;
    this->fail_after = after;
  }

  // Turns the tag into a Type 2 tag whose data area starts with `data`
  void set_type_2(const std::vector<uint8_t> &data, uint8_t capacity = 0x12) {
    this->memory_.assign(1024, 0);
    this->memory_[12] = 0xE1;
    this->memory_[13] = 0x10;
    this->memory_[14] = capacity;
    std::copy(data.begin(), data.end(), this->memory_.begin() + 16);
  }

  std::vector<uint8_t> pages_read;
  int silent_page{-1};
  int corrupt_page{-1};
  bool offline{false};
  uint8_t fail_opcode{0};
  int fail_after{-1};

 protected:
  void read_register_(uint8_t reg, uint8_t *out) {
    *out = 0;
    if (reg == st25r::ST25R_REG_IC_IDENTITY) {
      *out = 0x2A;
    } else if (reg == st25r::ST25R_REG_IRQ_MAIN) {
      *out = this->irq_;
      this->irq_ = 0;
    } else if (reg == st25r::ST25R_REG_FIFO_STATUS1) {
      *out = this->fifo_.size();
    }
  }

  void run_command_(uint8_t command) {
    if (command == st25r::ST25R_CMD_CLEAR_FIFO) {
      this->fifo_.clear();
    } else if (command == st25r::ST25R_CMD_TRANSMIT_WUPA) {
      this->irq_ = IRQ_RXE;
    } else if (command == st25r::ST25R_CMD_TRANSMIT_WITHOUT_CRC) {
      this->fifo_ = {0x74, 0x10, 0x37, 0x94, 0x74 ^ 0x10 ^ 0x37 ^ 0x94};
      this->irq_ = IRQ_TXE_RXE;
    } else if (command == st25r::ST25R_CMD_TRANSMIT_WITH_CRC) {
      this->irq_ = IRQ_TXE_RXE;
      if (this->sent_[0] == nfc::MIFARE_CMD_READ) {
        this->read_pages_(this->sent_[1]);
      } else if (this->memory_.empty()) {
        this->fifo_ = {0x08, 0xB6, 0xDD};
      } else {
        this->fifo_ = {0x00, 0xFE, 0x51};
      }
    }
  }

  void read_pages_(uint8_t page) {
    this->pages_read.push_back(page);
    if (page == this->silent_page) {
      this->irq_ = 0;
      return;
    }
    const auto start = this->memory_.begin() + page * 4;
    this->fifo_.assign(start, start + 16);
    const uint16_t crc = crc16(this->fifo_.data(), 16, 0x6363, 0x8408);
    this->fifo_.push_back(crc & 0xFF);
    this->fifo_.push_back(crc >> 8);
    if (page == this->corrupt_page)
      this->fifo_[5] ^= 0x01;
  }

  std::vector<uint8_t> memory_;
  std::vector<uint8_t> sent_;
  std::vector<uint8_t> fifo_;
  uint8_t irq_{0};
};

class ST25RI2CTest : public ::testing::Test {
 protected:
  void SetUp() override {
    this->reader_.set_i2c_bus(&this->chip_);
    this->reader_.set_i2c_address(ADDRESS);
    this->reader_.add_on_tag_callback([this](const std::string &uid, const nfc::NfcTag &tag) {
      this->tags_.push_back(uid);
      this->type_ = tag.get_tag_type();
      this->payloads_.clear();
      if (tag.has_ndef_message()) {
        for (const auto &record : tag.get_ndef_message()->get_records())
          this->payloads_.push_back(record->get_payload());
      }
    });
    this->reader_.add_on_tag_removed_callback([this](const std::string &, const nfc::NfcTag &) { this->removed_++; });
  }

  void scan_() {
    this->run_at_([this] { this->reader_.update(); });
    for (int i = 0; i < 80; i++)
      this->run_at_([this] { this->reader_.loop(); });
  }

  template<typename F> void run_at_(F &&step) {
    this->now_ += 11;
    LoopBlockingGuard guard{nullptr, nullptr, this->now_};
    step();
  }

  FakeChip chip_;
  ST25RI2C reader_;
  std::vector<std::string> tags_;
  std::vector<std::string> payloads_;
  std::string type_;
  int removed_{0};
  uint32_t now_{1000};
};

TEST_F(ST25RI2CTest, ReadsTag) {
  this->reader_.setup();
  ASSERT_FALSE(this->reader_.is_failed());
  this->scan_();
  EXPECT_EQ(this->tags_, std::vector<std::string>{"74-10-37-94"});
  EXPECT_FALSE(this->reader_.status_has_warning());
}

TEST_F(ST25RI2CTest, SetupFailsWhenOneConfigurationWriteFails) {
  this->chip_.fail_once(st25r::ST25R_REG_TX_DRIVER_CONF);
  this->reader_.setup();
  EXPECT_TRUE(this->reader_.is_failed());
}

struct ScanFailure {
  const char *name;
  uint8_t opcode;
  int after;
};

class ST25RI2CScanFailureTest : public ST25RI2CTest, public ::testing::WithParamInterface<ScanFailure> {};

TEST_P(ST25RI2CScanFailureTest, FailedTransferEndsScanWithoutTag) {
  this->reader_.setup();
  this->chip_.fail_once(GetParam().opcode, GetParam().after);
  this->scan_();
  EXPECT_EQ(this->chip_.fail_after, -1) << "the transfer to fail was never sent";
  EXPECT_TRUE(this->tags_.empty());
  EXPECT_TRUE(this->reader_.status_has_warning());

  this->scan_();
  EXPECT_EQ(this->tags_.size(), 1u);
  EXPECT_FALSE(this->reader_.status_has_warning());
}

INSTANTIATE_TEST_SUITE_P(Transfers, ST25RI2CScanFailureTest,
                         ::testing::Values(ScanFailure{"InterruptStatus", REGISTER_READ | st25r::ST25R_REG_IRQ_MAIN, 0},
                                           ScanFailure{"WakeUpCommand", st25r::ST25R_CMD_TRANSMIT_WUPA, 0},
                                           ScanFailure{"UidFromFifo", FIFO_READ, 0},
                                           ScanFailure{"SakFromFifo", FIFO_READ, 1}),
                         [](const ::testing::TestParamInfo<ScanFailure> &info) {
                           return std::string(info.param.name);
                         });

TEST_F(ST25RI2CTest, OneFailedScanDoesNotRemoveTag) {
  this->reader_.setup();
  this->scan_();
  this->chip_.fail_once(FIFO_READ, 1);
  this->scan_();
  this->scan_();
  EXPECT_EQ(this->tags_.size(), 1u);
  EXPECT_EQ(this->removed_, 0);
}

TEST_F(ST25RI2CTest, LostModuleRemovesTagAndRecovers) {
  this->reader_.setup();
  this->scan_();
  this->chip_.offline = true;
  for (int i = 0; i < 3; i++)
    this->scan_();
  EXPECT_EQ(this->removed_, 1);
  EXPECT_TRUE(this->reader_.status_has_warning());

  this->chip_.offline = false;
  this->scan_();
  EXPECT_EQ(this->tags_.size(), 2u);
  EXPECT_FALSE(this->reader_.status_has_warning());
}

// The CRC_A example of ISO 14443-3 annex B, and the known answer of a MIFARE Classic SELECT
TEST(ST25RCrc, MatchesKnownFrames) {
  const uint8_t zeros[] = {0x00, 0x00};
  const uint8_t sak[] = {0x08};
  EXPECT_EQ(crc16(zeros, sizeof(zeros), 0x6363, 0x8408), 0x1EA0);
  EXPECT_EQ(crc16(sak, sizeof(sak), 0x6363, 0x8408), 0xDDB6);
}

static const std::string MATTER_CODE = "MT:Y.K90GSY00KA0648G00";

static std::vector<uint8_t> uri_record(const std::string &uri) {
  std::vector<uint8_t> record = {0xD1, 0x01, static_cast<uint8_t>(uri.size() + 1), 0x55, 0x00};
  record.insert(record.end(), uri.begin(), uri.end());
  return record;
}

static std::vector<uint8_t> operator+(std::vector<uint8_t> a, const std::vector<uint8_t> &b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

TEST_F(ST25RI2CTest, ReadsMatterCodeAfterLockControlTlv) {
  this->chip_.set_type_2(std::vector<uint8_t>{0x01, 0x03, 0xA0, 0x0C, 0x34, 0x03, 0x1B} + uri_record(MATTER_CODE));
  this->reader_.setup();
  this->scan_();
  EXPECT_EQ(this->payloads_, std::vector<std::string>{MATTER_CODE});
  EXPECT_EQ(this->type_, nfc::NFC_FORUM_TYPE_2);
  EXPECT_EQ(this->chip_.pages_read, (std::vector<uint8_t>{3, 7, 11}));

  // The same tag is not read again
  this->scan_();
  EXPECT_EQ(this->tags_.size(), 1u);
  EXPECT_EQ(this->chip_.pages_read.size(), 3u);
}

TEST_F(ST25RI2CTest, ReadsMessageInsideFirstPages) {
  this->chip_.set_type_2(std::vector<uint8_t>{0x00, 0x03, 0x07} + uri_record("ab"));
  this->reader_.setup();
  this->scan_();
  EXPECT_EQ(this->payloads_, std::vector<std::string>{"ab"});
  EXPECT_EQ(this->chip_.pages_read, std::vector<uint8_t>{3});
}

TEST_F(ST25RI2CTest, ReadsMessageWithLongLength) {
  const std::string text(400, 'x');
  const uint16_t payload = text.size() + 1;
  std::vector<uint8_t> data = {
      0x03, 0xFF, 0x01, 0x98, 0xC1, 0x01, 0x00, 0x00, static_cast<uint8_t>(payload >> 8), static_cast<uint8_t>(payload),
      0x55, 0x00};
  this->chip_.set_type_2(data + std::vector<uint8_t>(text.begin(), text.end()), 0x6D);
  this->reader_.setup();
  this->scan_();
  EXPECT_EQ(this->payloads_, std::vector<std::string>{text});
}

struct UnreadableTag {
  const char *name;
  std::vector<uint8_t> data;
  uint8_t capacity;
  int silent_page;
  int corrupt_page;
};

class ST25RI2CUnreadableTest : public ST25RI2CTest, public ::testing::WithParamInterface<UnreadableTag> {};

TEST_P(ST25RI2CUnreadableTest, ReportsUidWithoutMessage) {
  this->chip_.set_type_2(GetParam().data, GetParam().capacity);
  this->chip_.silent_page = GetParam().silent_page;
  this->chip_.corrupt_page = GetParam().corrupt_page;
  this->reader_.setup();
  this->scan_();
  EXPECT_EQ(this->tags_, std::vector<std::string>{"74-10-37-94"});
  EXPECT_TRUE(this->payloads_.empty());
  EXPECT_FALSE(this->reader_.status_has_warning());
}

static const std::vector<uint8_t> MATTER_TLV = std::vector<uint8_t>{0x03, 0x1B} + uri_record(MATTER_CODE);

INSTANTIATE_TEST_SUITE_P(Tags, ST25RI2CUnreadableTest,
                         ::testing::Values(UnreadableTag{"Empty", {0x03, 0x00, 0xFE}, 0x12, -1, -1},
                                           UnreadableTag{"Terminated", {0xFE}, 0x12, -1, -1},
                                           UnreadableTag{"LargerThanTag", MATTER_TLV, 0x02, -1, -1},
                                           UnreadableTag{"NoAnswer", MATTER_TLV, 0x12, 3, -1},
                                           UnreadableTag{"LostHalfway", MATTER_TLV, 0x12, 7, -1},
                                           UnreadableTag{"BadCrc", MATTER_TLV, 0x12, -1, 7}),
                         [](const ::testing::TestParamInfo<UnreadableTag> &info) {
                           return std::string(info.param.name);
                         });

TEST_F(ST25RI2CTest, FailedTransferDuringNdefReadIsRetriedOnNextScan) {
  this->chip_.set_type_2(MATTER_TLV);
  this->reader_.setup();
  this->chip_.fail_once(FIFO_READ, 3);
  this->scan_();
  EXPECT_EQ(this->chip_.fail_after, -1);
  EXPECT_TRUE(this->tags_.empty());
  this->scan_();
  EXPECT_EQ(this->payloads_, std::vector<std::string>{MATTER_CODE});
}

}  // namespace esphome::st25r_i2c::testing
