#pragma once

#include <charconv>
#include <cstdint>
#include <iostream>
#include <string_view>

#include "types.hpp"

namespace me {

class InputParser {
 public:
  // Parses one line into a typed request without allocating (string_view
  // tokens, std::from_chars). Returns false if the line is not a valid request,
  // after reporting why on err; empty lines return false silently.
  static bool parse_line(std::string_view line, InboundMessage& out,
                         std::ostream& err = std::cerr) noexcept {
    line = trim(line);
    if (line.empty()) [[unlikely]] {
      return false;
    }
    if (line.back() == ',') [[unlikely]] {
      err << "Error: trailing comma: " << line << '\n';
      return false;
    }

    // 1. The message type, as a typed enum.
    const auto type_tok = extract_token(line);
    InboundMsgType msg_type{};
    if (!to_msg_type(type_tok, msg_type)) [[unlikely]] {
      err << "Error: invalid or unknown msg_type token '" << type_tok << "'\n";
      return false;
    }

    // 2. The rest of the line, according to the type.
    switch (msg_type) {
      case InboundMsgType::AddOrder:
        return parse_add_order(line, out, err);

      case InboundMsgType::CancelOrder:
        return parse_cancel_order(line, out, err);
    }

    return false;
  }

 private:
  static bool parse_add_order(std::string_view line, InboundMessage& out,
                              std::ostream& err) noexcept {
    // Expected format remaining: <orderid>,<side>,<quantity>,<price>
    OrderId order_id{0};
    const auto id_tok = extract_token(line);
    if (!parse_integral(id_tok, order_id) || order_id == 0) [[unlikely]] {
      err << "Error: invalid order_id token '" << id_tok << "'\n";
      return false;
    }

    Side side{};
    const auto side_tok = extract_token(line);
    if (!to_side(side_tok, side)) [[unlikely]] {
      err << "Error: invalid side token '" << side_tok << "'\n";
      return false;
    }

    Quantity quantity{0};
    const auto qty_tok = extract_token(line);
    if (!parse_integral(qty_tok, quantity) || quantity == 0 || quantity > kMaxQuantity)
        [[unlikely]] {
      err << "Error: invalid quantity token '" << qty_tok << "'\n";
      return false;
    }

    Price price{0};
    const auto price_tok = extract_token(line);
    if (!parse_price(price_tok, price)) [[unlikely]] {
      err << "Error: invalid price token '" << price_tok << "'\n";
      return false;
    }

    // Reject if extra unparsed tokens remain on the line
    if (!line.empty()) [[unlikely]] {
      err << "Error: unexpected extra token after price: " << line << '\n';
      return false;
    }

    out = AddOrderRequest{.order_id = order_id, .side = side, .quantity = quantity, .price = price};
    return true;
  }

  static bool parse_cancel_order(std::string_view line, InboundMessage& out,
                                 std::ostream& err) noexcept {
    // Expected format remaining: <orderid>
    OrderId order_id{0};
    const auto id_tok = extract_token(line);
    if (!parse_integral(id_tok, order_id) || order_id == 0) [[unlikely]] {
      err << "Error: invalid cancel order_id token '" << id_tok << "'\n";
      return false;
    }

    if (!line.empty()) [[unlikely]] {
      err << "Error: unexpected extra token on cancel: " << line << '\n';
      return false;
    }

    out = CancelOrderRequest{.order_id = order_id};
    return true;
  }

  // Advances the string_view window past the next comma delimiter
  [[nodiscard]] static std::string_view extract_token(std::string_view& remaining) noexcept {
    if (remaining.empty()) {
      return {};
    }

    const auto delim_pos = remaining.find(',');
    if (delim_pos == std::string_view::npos) {
      const auto token = remaining;
      remaining = {};
      return token;
    }

    const auto token = remaining.substr(0, delim_pos);
    remaining.remove_prefix(delim_pos + 1);
    return token;
  }

  template <typename T>
  [[nodiscard]] static bool parse_integral(std::string_view sv, T& out) noexcept {
    if (sv.empty()) return false;

    const auto* const begin = sv.data();
    const auto* const end = begin + sv.size();
    auto [ptr, ec] = std::from_chars(begin, end, out);
    return (ec == std::errc{}) && (ptr == end);
  }

  [[nodiscard]] static bool parse_price(std::string_view sv, Price& out) noexcept {
    if (sv.empty()) return false;
    // Optional leading minus: the assignment does not restrict prices to positive
    // values, and some instruments (spreads, some futures) can trade below zero.
    const bool negative(sv.front() == '-');
    if (negative) {
      sv.remove_prefix(1);
    }
    if (sv.empty() || sv.find('-') != std::string_view::npos) {
      return false;  // a minus sign anywhere else is invalid
    }

    const auto dot_pos = sv.find('.');
    if (dot_pos == std::string_view::npos) {
      std::int64_t whole = 0;
      if (!parse_integral(sv, whole)) return false;
      if (whole > kMaxPriceWhole) return false;  // keeps whole * kPriceScale within int64
      out = whole * kPriceScale;
      if (negative) {
        out = -out;
      }
      return true;
    }

    const auto whole_str = sv.substr(0, dot_pos);
    const auto frac_str = sv.substr(dot_pos + 1);

    if (frac_str.empty()) return false;  // Require digits after decimal

    std::int64_t whole = 0;
    if (!whole_str.empty() && !parse_integral(whole_str, whole)) {
      return false;
    }
    if (whole > kMaxPriceWhole) return false;

    // more than kDecimalPlaces decimals: rejected rather than rounded
    constexpr auto kMaxDecimals = static_cast<std::size_t>(kDecimalPlaces);
    if (frac_str.size() > kMaxDecimals) return false;
    std::int64_t frac = 0;
    if (!parse_integral(frac_str, frac)) {
      return false;
    }

    for (std::size_t i = frac_str.size(); i < kMaxDecimals; ++i) {
      frac *= 10;
    }

    out = whole * kPriceScale + frac;
    if (negative) {
      out = -out;
    }
    return true;
  }

  [[nodiscard]] static std::string_view trim(std::string_view sv) noexcept {
    const auto is_ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!sv.empty() && is_ws(sv.front())) {
      sv.remove_prefix(1);
    }
    while (!sv.empty() && is_ws(sv.back())) {
      sv.remove_suffix(1);
    }
    return sv;
  }
};

}  // namespace me
