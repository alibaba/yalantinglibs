#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <ylt/coro_io/ibverbs/ib_device.hpp>
#include <ylt/coro_io/ibverbs/ib_socket.hpp>

#include "doctest.h"

using namespace coro_io;

namespace {
struct scoped_rdma_device_name {
  static constexpr auto key = "YLT_RDMA_DEV_NAME";
  std::optional<std::string> previous;

  explicit scoped_rdma_device_name(const char* name) {
    if (const char* value = std::getenv(key)) {
      previous = value;
    }
    REQUIRE(setenv(key, name, 1) == 0);
  }

  ~scoped_rdma_device_name() {
    if (previous) {
      setenv(key, previous->c_str(), 1);
    }
    else {
      unsetenv(key);
    }
  }
};
}  // namespace

TEST_CASE("test device list") {
  auto& inst = detail::ib_devices_t::instance();
  auto list = inst.get_devices();
  REQUIRE(!list.empty());
  CHECK(inst.size());
  auto dev = inst.at(list[0]->name);
  CHECK(dev != nullptr);

  const char* name = std::getenv("YLT_RDMA_DEV_NAME");
  CHECK(inst.at("") == (name && *name ? inst.at(name) : dev));

  for (auto dev : list) {
    ELOG_INFO << dev->dev_name;
  }

  CHECK_THROWS_AS(inst[inst.size()], std::out_of_range);
  CHECK_THROWS_AS(inst.at("no such a device"), std::out_of_range);
}

TEST_CASE("default RDMA device selection") {
  auto& inst = detail::ib_devices_t::instance();
  const auto& available = g_ib_device_manager()->get_dev_list();
  REQUIRE(!available.empty());
  // Prefer a usable device other than the first one in the verbs list.
  auto it = available.begin();
  if (available.size() > 1 && it->first == inst[0]->name) {
    ++it;
  }
  const auto& name = it->first;

  SUBCASE("YLT_RDMA_DEV_NAME selects the default device") {
    scoped_rdma_device_name env(name.c_str());
    CHECK(inst.at("") == inst.at(name));
    CHECK(ib_device_t::create({})->name() == name);
    ib_device_manager_t manager;
    REQUIRE(manager.find_device(""));
    CHECK(manager.find_device("")->name() == name);
  }

  SUBCASE("the first named lookup does not set the global default") {
    scoped_rdma_device_name env(name.c_str());
    const ib_device_t::config_t query{
        .dev_name = "no such device",
        .buffer_pool_config = {.buffer_size = 8192}};
    // main() already initialized the singleton. Use the same initialization
    // path with a fresh manager.
    ib_device_manager_t manager(detail::global_ib_manager_config(query));
    CHECK_FALSE(manager.find_device(query.dev_name));
    auto dev = manager.find_device("");
    REQUIRE(dev);
    CHECK(dev->name() == name);
    CHECK(dev->get_buffer_pool()->buffer_size() == 8192);
  }

  SUBCASE("empty YLT_RDMA_DEV_NAME preserves the original defaults") {
    scoped_rdma_device_name env("");
    CHECK(inst.at("") == inst[0]);
    ib_device_manager_t manager;
    auto list = inst.get_devices();
    auto first = std::find_if(list.begin(), list.end(), [&](auto dev) {
      return manager.get_dev_list().contains(dev->name);
    });
    REQUIRE(first != list.end());
    CHECK(manager.find_device("") == manager.find_device((*first)->name));
    if (first == list.begin()) {
      CHECK(ib_device_t::create({})->name() == inst[0]->name);
    }
  }

  SUBCASE("a failed device initialization leaves no default") {
    scoped_rdma_device_name env(name.c_str());
    const ib_device_t::config_t invalid{.port = 255};
    CHECK_THROWS_AS(ib_device_t::create(invalid), std::system_error);
    ib_device_manager_t manager(invalid);
    CHECK_FALSE(manager.find_device(""));
  }

  SUBCASE("missing YLT_RDMA_DEV_NAME target never falls back") {
    scoped_rdma_device_name env("no such device");
    CHECK_THROWS_AS(inst.at(""), std::out_of_range);
    CHECK_THROWS_AS(ib_device_t::create({}), std::out_of_range);
    // main() caches the process default before this subcase changes the
    // environment.
    if (env.previous == "no such device") {
      REQUIRE_FALSE(get_global_ib_device());
      try {
        ib_socket_t soc;
        FAIL("expected ib_socket_t construction to fail");
      } catch (const std::system_error& err) {
        CHECK(err.code() == std::errc::no_such_device);
      }
    }
    ib_device_manager_t manager;
    CHECK_FALSE(manager.find_device(""));
    CHECK(manager.find_device(name));

    CHECK(inst.at(name)->name == name);
    CHECK(ib_device_t::create({name})->name() == name);
    ib_device_manager_t configured({name});
    REQUIRE(configured.find_device(""));
    CHECK(configured.find_device("")->name() == name);
  }
}

TEST_CASE("test device") {
  auto dev = ib_device_t::create({});

  auto name = dev->name();
  CHECK(!name.empty());
  auto ctx = dev->context();
  CHECK(ctx);
  auto pd = dev->pd();
  CHECK(pd);
  CHECK(dev->port() == 1);
  CHECK(dev->gid_index() >= 0);
  auto& attr = dev->attr();
}

TEST_CASE("test device invalid") {
  CHECK_THROWS_AS(ib_device_t::create({"", 3}), std::system_error);
  CHECK_THROWS_AS(ib_device_t::create({"no such"}), std::out_of_range);
}

TEST_CASE("device watcher stops across threads and unregisters") {
  using manager = ib_device_t::async_event_watcher_manager_t;
  using state = ib_device_t::async_event_watcher_state_t;
  state uninitialized;
  uninitialized.stop();
  CHECK(uninitialized.stopped);

  auto& pool = g_io_context_pool();
  for (int i = 0; i < 16; ++i) {
    auto dev = ib_device_t::create({});
    // Inspect the registry only on the watcher's single-threaded executor.
    using watcher_ptr = std::shared_ptr<state>;
    using executor_ptr = coro_io::ExecutorWrapper<>*;
    auto lookup = [key = dev.get()](
                      executor_ptr executor,
                      std::chrono::steady_clock::time_point deadline) {
      auto p = std::make_shared<std::promise<std::shared_ptr<state>>>();
      auto result = p->get_future();
      executor->schedule([p, executor, key] {
        auto* table = executor->get_data<manager>(manager::key);
        p->set_value(table && table->count(key) ? table->at(key).lock()
                                                : nullptr);
      });
      REQUIRE(result.wait_until(deadline) == std::future_status::ready);
      return result.get();
    };
    auto executors = pool.get_all_executor();
    const auto hint = pool.current_io_context() % pool.pool_size();
    executor_ptr executor = nullptr;
    watcher_ptr watcher;
    const auto locate_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
      watcher = lookup(executors[hint].get(), locate_deadline);
      if (watcher) {
        executor = executors[hint].get();
        break;
      }
      for (auto& candidate : executors) {
        if (candidate.get() == executors[hint].get()) {
          continue;
        }
        watcher = lookup(candidate.get(), locate_deadline);
        if (watcher) {
          executor = candidate.get();
          break;
        }
      }
      if (executor) {
        break;
      }
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < locate_deadline);
    REQUIRE(watcher);
    std::thread closer([dev = std::move(dev)]() mutable {
      dev.reset();
    });
    if (i % 2) {
      watcher->stop();
    }
    closer.join();
    const auto unregister_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    auto lookup_registered = [&] {
      return lookup(executor, unregister_deadline);
    };
    while (lookup_registered() &&
           std::chrono::steady_clock::now() < unregister_deadline) {
      std::this_thread::yield();
    }
    CHECK_FALSE(lookup_registered());
    {
      std::lock_guard lock(watcher->mtx);
      CHECK(watcher->stopped);
      CHECK_FALSE(watcher->fd);
    }
  }
}
