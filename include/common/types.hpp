#pragma once

#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <variant>

namespace me {

using OrderId = std::uint64_t;
using Quantity = std::uint64_t;
using Price = std::int64_t;

constexpr std::int64_t decimal_places_of(std::int64_t n) {
  std::int64_t places = 0;
  while (n > 1) {
    n /= 10;
    places++;
  }
  return places;
}

// Fixed multiplier to represent prices with up to 4 decimal places
constexpr std::int64_t kPriceScale = 10'000LL;
constexpr std::int64_t kDecimalPlaces = decimal_places_of(kPriceScale);

// Largest accepted integer part of a price: 10^9 covers any instrument, and
// whole * kPriceScale (at most 10^13) stays far below the int64 limit (~9.2 * 10^18).
constexpr std::int64_t kMaxPriceWhole = 1'000'000'000LL;

// Largest accepted quantity, 2^32 - 1. Quantities are stored in 64 bits, so the total
// volume of a level cannot overflow even with every pool slot at this size.
constexpr Quantity kMaxQuantity = std::numeric_limits<std::uint32_t>::max();

enum class InboundMsgType : std::uint8_t { AddOrder = 0, CancelOrder = 1 };

enum class OutboundMsgType : std::uint8_t {
  TradeEvent = 2,
  OrderFullyFilled = 3,
  OrderPartiallyFilled = 4
};

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

// Wire string conversions for the parser
[[nodiscard]] constexpr bool to_msg_type(std::string_view sv, InboundMsgType& out) noexcept {
  if (sv == "0") {
    out = InboundMsgType::AddOrder;
    return true;
  }
  if (sv == "1") {
    out = InboundMsgType::CancelOrder;
    return true;
  }
  return false;
}

[[nodiscard]] constexpr bool to_side(std::string_view sv, Side& out) noexcept {
  if (sv == "0") {
    out = Side::Buy;
    return true;
  }
  if (sv == "1") {
    out = Side::Sell;
    return true;
  }
  return false;
}

struct AddOrderRequest {
  OrderId order_id{0};
  Side side{Side::Buy};
  Quantity quantity{0};
  Price price{0};
};

struct CancelOrderRequest {
  OrderId order_id{0};
};

// Represent any valid inbound message parsed from the feed
using InboundMessage = std::variant<AddOrderRequest, CancelOrderRequest>;

// Writes a fixed-point price at dst in its shortest decimal form (1025, 10.5,
// -0.5) and returns one past the last character. No allocation.
inline char* format_price_to(char* dst, Price price) noexcept {
  // Negative prices: the sign, then the magnitude.
  if (price < 0) {
    *dst++ = '-';
    price = -price;
  }
  const std::int64_t whole = price / kPriceScale;
  std::int64_t fractional = price % kPriceScale;

  constexpr int kMaxWholeDigits = std::numeric_limits<std::int64_t>::digits10 + 1;  // 19
  auto [ptr, _] = std::to_chars(dst, dst + kMaxWholeDigits, whole);
  dst = ptr;

  if (fractional > 0) {
    *dst++ = '.';

    char frac_buf[kDecimalPlaces];
    for (std::int64_t i = kDecimalPlaces - 1; i >= 0; --i) {
      frac_buf[i] = static_cast<char>('0' + (fractional % 10));
      fractional /= 10;
    }

    std::size_t end = static_cast<std::size_t>(kDecimalPlaces);
    while (end > 0 && frac_buf[end - 1] == '0') {
      --end;
    }

    std::memcpy(dst, frac_buf, end);
    dst += end;
  }

  return dst;
}

inline std::string format_price(Price price) {
  char buf[32];
  char* end = format_price_to(buf, price);
  return std::string(buf, static_cast<std::size_t>(end - buf));
}

}  // namespace me
