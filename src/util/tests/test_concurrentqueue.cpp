/*
 * Copyright (c) 2023, Alibaba Group Holding Limited;
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include <doctest.h>
#include <ylt/util/concurrentqueue.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

namespace {
namespace mc = ylt::detail::moodycamel;
using clock_type = std::chrono::steady_clock;

TEST_CASE("Implicit producer reuses a block drained by two consumers") {
  using Queue = mc::ConcurrentQueue<std::unique_ptr<int>>;
  constexpr int size = Queue::QUEUE_BLOCK_SIZE;
  Queue queue(size);
  for (int i = 0; i < size; ++i) {
    REQUIRE(queue.try_enqueue(std::make_unique<int>(i)));
  }

  bool bulk = false;
  SUBCASE("try_dequeue") {}
  SUBCASE("try_dequeue_bulk") { bulk = true; }

  std::array<std::unique_ptr<int>, size> items;
  const auto deadline = clock_type::now() + std::chrono::seconds(5);
  std::atomic<int> ready{0};
  std::atomic<int> finished{0};
  auto consume = [&](int offset) {
    ready.fetch_add(1, std::memory_order_acq_rel);
    while (ready.load(std::memory_order_acquire) != 2) {
      if (clock_type::now() >= deadline) {
        return;
      }
      std::this_thread::yield();
    }
    if (bulk) {
      queue.try_dequeue_bulk(items.begin() + offset, size / 2);
    }
    else {
      for (int i = 0; i < size / 2; ++i) {
        queue.try_dequeue(items[offset + i]);
      }
    }
    finished.fetch_add(1, std::memory_order_relaxed);
  };
  std::thread first(consume, 0);
  std::thread second(consume, size / 2);

  // Only the queue should synchronize slot destruction with reuse. Joining
  // here or waiting with acquire semantics would hide a missing acquire.
  while (finished.load(std::memory_order_relaxed) != 2 &&
         clock_type::now() < deadline) {
    std::this_thread::yield();
  }
  // try_enqueue cannot allocate another block; retry until the free-list head
  // release becomes visible on weakly-ordered architectures.
  int reused = 0;
  while (reused < size && clock_type::now() < deadline) {
    if (queue.try_enqueue(std::make_unique<int>(reused))) {
      ++reused;
    }
    else {
      std::this_thread::yield();
    }
  }
  first.join();
  second.join();

  REQUIRE(finished.load(std::memory_order_relaxed) == 2);
  REQUIRE(reused == size);
  std::array<bool, size> seen{};
  for (auto& item : items) {
    REQUIRE(item);
    REQUIRE(*item >= 0);
    REQUIRE(*item < size);
    CHECK_FALSE(seen[*item]);
    seen[*item] = true;
  }
  for (int i = 0; i < size; ++i) {
    std::unique_ptr<int> item;
    REQUIRE(queue.try_dequeue(item));
    REQUIRE(item);
    CHECK(*item == i);
  }
}

#ifdef MOODYCAMEL_CPP11_THREAD_LOCAL_SUPPORTED
TEST_CASE("Queue destruction during implicit producer thread exit") {
  auto queue = std::make_unique<mc::ConcurrentQueue<int>>();
  const auto deadline = clock_type::now() + std::chrono::seconds(5);
  std::atomic<bool> enqueued{false};
  bool success = false;
  std::atomic<bool> traversing{false};
  // Listeners run in reverse registration order. This callback runs just
  // after the notifier reads the now inactive producer's next pointer.
  mc::details::ThreadExitListener marker{};
  marker.callback = [](void* data) {
    static_cast<std::atomic<bool>*>(data)->store(true,
                                                 std::memory_order_relaxed);
  };
  marker.userData = &traversing;
  std::thread producer([&] {
    mc::details::ThreadExitNotifier::subscribe(&marker);
    success = queue->enqueue(42);
    enqueued.store(true, std::memory_order_release);
  });

  while (!enqueued.load(std::memory_order_acquire) &&
         clock_type::now() < deadline) {
    std::this_thread::yield();
  }
  // Publish the enqueue, but leave synchronization with the traversal to
  // the producer destructor's unsubscribe.
  while (!traversing.load(std::memory_order_relaxed) &&
         clock_type::now() < deadline) {
    std::this_thread::yield();
  }
  const bool observed_traversal = traversing.load(std::memory_order_relaxed);
  queue.reset();
  producer.join();
  REQUIRE(enqueued.load(std::memory_order_relaxed));
  CHECK(observed_traversal);
  CHECK(success);
}
#endif
}  // namespace
