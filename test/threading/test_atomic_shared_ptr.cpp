#include <gtest/gtest.h>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>
#include "scorpio_utils/threading/atomic_shared_ptr.hpp"

using scorpio_utils::threading::AtomicSharedPtr;

TEST(AtomicSharedPtr, LoadStoreExchange) {
  AtomicSharedPtr<int> ptr;
  EXPECT_EQ(ptr.load(), nullptr);
  const auto first = std::make_shared<int>(1);
  ptr.store(first);
  EXPECT_EQ(ptr.load(), first);
  const auto second = std::make_shared<int>(2);
  EXPECT_EQ(ptr.exchange(second), first);
  EXPECT_EQ(ptr.load(), second);
  EXPECT_EQ(ptr.exchange(nullptr), second);
  EXPECT_EQ(ptr.load(), nullptr);
  EXPECT_EQ(first.use_count(), 1) << "A replaced object must not be kept";
  EXPECT_EQ(second.use_count(), 1) << "A replaced object must not be kept";
}

TEST(AtomicSharedPtr, ReplacedWhileOthersRead) {
  AtomicSharedPtr<const std::vector<size_t>> ptr(std::make_shared<const std::vector<size_t>>(8, 0));
  std::atomic<bool> stop(false);
  std::vector<std::thread> readers;
  for (size_t i = 0; i < 3; ++i) {
    readers.emplace_back([&]() {
        size_t last = 0;
        while (!stop.load(std::memory_order_relaxed)) {
          const auto value = ptr.load();
          ASSERT_EQ(value->size(), 8u);
          ASSERT_EQ(value->front(), value->back());
          ASSERT_GE(value->front(), last);
          last = value->front();
        }
    });
  }
  for (size_t i = 1; i <= 20000; ++i) {
    ptr.store(std::make_shared<const std::vector<size_t>>(8, i));
  }
  stop.store(true, std::memory_order_relaxed);
  for (auto& reader : readers) {
    reader.join();
  }
  EXPECT_EQ(ptr.load()->front(), 20000u);
}
