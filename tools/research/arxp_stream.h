// Copyright (c) 2026, Eric Werness
// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

namespace arixv {
inline namespace v1 {
class ResidualStream {
 public:
  // Encoder input and decoder output both include the five header words.
  ResidualStream(std::vector<uint32_t>& words, std::vector<uint8_t>& encoded);
  ResidualStream(std::vector<uint32_t>& words, const uint8_t* data, size_t len);
  ~ResidualStream();
  struct ObserveSpan {
    const uint32_t* words;
    uint32_t count;
  };
  void Observe(const uint32_t* instruction, uint32_t count);
  void ObserveBatch(const ObserveSpan* spans, size_t count);
  bool Through(size_t body_end);
  bool Finish();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace v1
}  // namespace arixv
