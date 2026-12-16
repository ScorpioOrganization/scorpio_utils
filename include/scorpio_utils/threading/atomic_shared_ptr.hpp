/*
 * scorpio_utils - Scorpio Utility Library for C++
 * Copyright (C) 2026 Igor Zaworski
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <atomic>
#include <memory>
#include <utility>
#include "scorpio_utils/decorators.hpp"

namespace scorpio_utils::threading {
/**
 * A `std::shared_ptr` that threads can replace while others read it (`std::atomic<std::shared_ptr>` of C++20).
 *
 * Readers work on the copy `load()` gives them: it keeps the object alive, also when the pointer is replaced meanwhile.
 * Only the pointer is protected, not the object.
 */
template<typename T>
class AtomicSharedPtr {
  std::shared_ptr<T> _ptr;

public:
  AtomicSharedPtr() = default;
  AtomicSharedPtr(std::shared_ptr<T> ptr)  // NOLINT
  : _ptr(std::move(ptr)) { }

  SCU_UNCOPYBLE(AtomicSharedPtr);
  SCU_UNMOVABLE(AtomicSharedPtr);

  SCU_ALWAYS_INLINE std::shared_ptr<T> load() const noexcept {
    return std::atomic_load_explicit(&_ptr, std::memory_order_acquire);
  }

  SCU_ALWAYS_INLINE void store(std::shared_ptr<T> ptr) noexcept {
    std::atomic_store_explicit(&_ptr, std::move(ptr), std::memory_order_release);
  }

  /// Replaces the pointer and returns the one before
  SCU_ALWAYS_INLINE std::shared_ptr<T> exchange(std::shared_ptr<T> ptr) noexcept {
    return std::atomic_exchange_explicit(&_ptr, std::move(ptr), std::memory_order_acq_rel);
  }
};
}  // namespace scorpio_utils::threading
