#include <infiniband/verbs.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <ostream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include "asio/ip/address.hpp"
#include "asio/ip/address_v4.hpp"
#include "asio/ip/tcp.hpp"
#include "asio/post.hpp"
#include "async_simple/Signal.h"
#include "async_simple/coro/Collect.h"
#include "async_simple/coro/Lazy.h"
#include "async_simple/coro/Sleep.h"
#include "async_simple/coro/SyncAwait.h"
#include "doctest.h"
#include "iguana/json_reader.hpp"
#include "iguana/json_writer.hpp"
#include "ylt/coro_io/coro_io.hpp"
#include "ylt/coro_io/data_view.hpp"
#include "ylt/coro_io/heterogeneous_buffer.hpp"
#include "ylt/coro_io/ibverbs/ib_buffer.hpp"
#include "ylt/coro_io/ibverbs/ib_error.hpp"
#include "ylt/coro_io/ibverbs/ib_io.hpp"
#include "ylt/coro_io/ibverbs/ib_socket.hpp"
#include "ylt/coro_io/io_context_pool.hpp"
#include "ylt/easylog.hpp"
#include "ylt/easylog/record.hpp"
#include "ylt/reflection/user_reflect_macro.hpp"
#include "ylt/standalone/iguana/prettify.hpp"
#include "ylt/struct_json/json_reader.h"
#include "ylt/struct_json/json_writer.h"
struct config_t {
  std::size_t buffer_size = 256 * 1024;
  std::size_t request_size = 20 * 1024 * 1024 + 1;
  std::size_t recv_buffer_cnt = 8;
  std::size_t send_buffer_cnt = 4;
  int concurrency = 50;
  int test_type = 0;
  int enable_log = 0;
  bool enable_server = true;
  std::string enable_client = "127.0.0.1";
  int port = 58110;
  int test_time = 10;
  int gpu_id = -1;
  std::string device_name = "";
};
YLT_REFL(config_t, buffer_size, request_size, recv_buffer_cnt, send_buffer_cnt,
         concurrency, test_type, enable_log, enable_server, enable_client, port,
         test_time, gpu_id, device_name);

config_t config;
std::shared_ptr<coro_io::ib_device_t> g_dev;
std::atomic<uint64_t> cnt[2];

std::atomic<uint64_t> connect_cnt;

using namespace std::chrono_literals;
using namespace std::literals;
async_simple::coro::Lazy<std::error_code> echo_connect(
    coro_io::ib_socket_t &soc) {
  ELOG_INFO << "start echo connect";
  ELOG_INFO << "start read from client";
  uint64_t sz;
  auto [ec, len] =
      co_await coro_io::async_read(soc, asio::buffer(&sz, sizeof(sz)));
  if (ec) [[unlikely]] {
    ELOG_INFO << "err when read client:" << ec.message();
    co_return ec;
  }
  if (len != sizeof(sz)) {
    co_return std::make_error_code(std::errc::protocol_error);
  }
  std::string buffer(sz, '\0');
  std::tie(ec, len) =
      co_await coro_io::async_read(soc, std::string_view{buffer});
  if (ec) [[unlikely]] {
    co_return ec;
  }
  else if (len != sz) {
    co_return std::make_error_code(std::errc::protocol_error);
  }
  cnt[0] += len;
  ELOG_INFO << "read data ok:" << len;
  char ch = 'A';
  auto s_view = std::string_view{&ch, 1};
  coro_io::heterogeneous_buffer ib;
  while (true) {
    ELOG_DEBUG << "start read from client" << &soc;
    auto [r, s] = co_await async_simple::coro::collectAll(
        coro_io::async_read(soc, asio::buffer(&sz, sizeof(sz))),
        coro_io::async_write(soc, s_view));
    ELOG_DEBUG << "server waiting io for r/w from client over" << &soc;

    if (r.hasError() || s.hasError()) [[unlikely]] {
      co_return std::make_error_code(std::errc::io_error);
    }
    if (s.value().first) [[unlikely]] {
      co_return s.value().first;
    }
    if (s.value().second != 1) {
      co_return std::make_error_code(std::errc::protocol_error);
    }
    // Only a close between complete frames can end the exchange normally.
    if (r.value().first == std::errc::operation_canceled &&
        r.value().second == 0) {
      co_return std::error_code{};
    }
    if (r.value().first) [[unlikely]] {
      co_return r.value().first;
    }
    if (r.value().second != sizeof(sz)) {
      co_return std::make_error_code(std::errc::protocol_error);
    }
    if (ib.size() != sz) {
      ib = coro_io::heterogeneous_buffer(sz, config.gpu_id);
    }
    auto [ec, len] = co_await coro_io::async_read(soc, coro_io::data_view{ib});
    if (ec) [[unlikely]] {
      co_return ec;
    }
    else if (len != sz) {
      co_return std::make_error_code(std::errc::protocol_error);
    }
    cnt[0] += len;
    ELOG_DEBUG << "read data ok:" << len;
  }
  co_return std::error_code{};
}

ibv_sge make_sge(ibv_mr &mr) {
  ibv_sge sge{};
  sge.addr = (uint64_t)mr.addr;
  sge.length = mr.length;
  sge.lkey = mr.lkey;
  return sge;
}

async_simple::coro::Lazy<std::error_code> echo_connect_read_some(
    coro_io::ib_socket_t &soc) {
  ELOG_INFO << "start echo connect";
  coro_io::heterogeneous_buffer ib(config.buffer_size, config.gpu_id);
  ELOG_INFO << "start read from client";
  auto [ec, len] =
      co_await coro_io::async_read_some(soc, coro_io::data_view{ib});
  if (ec) [[unlikely]] {
    ELOG_INFO << "err when read client:" << ec.message();
    co_return ec;
  }
  if (len == 0) {
    co_return std::make_error_code(std::errc::protocol_error);
  }
  cnt[0] += len;
  ELOG_INFO << "read data ok:" << len;
  bool acked = false, peer_closing = false;
  while (true) {
    ELOG_DEBUG << "start read from client" << &soc;
    if (peer_closing) {
      // Data queued before the close marker can still be read after sends fail.
      std::tie(ec, len) =
          co_await coro_io::async_read_some(soc, coro_io::data_view{ib});
    }
    else {
      auto [r, s] = co_await async_simple::coro::collectAll(
          coro_io::async_read_some(soc, coro_io::data_view{ib}),
          coro_io::async_write(
              soc,
              coro_io::data_view{std::string_view{ib.data(), 1}, ib.gpu_id()}));
      ELOG_DEBUG << "server waiting io for r/w from client over" << &soc;

      if (r.hasError() || s.hasError()) [[unlikely]] {
        co_return std::make_error_code(std::errc::io_error);
      }
      auto [write_ec, written] = s.value();
      if (!write_ec) {
        if (written != 1) {
          co_return std::make_error_code(std::errc::protocol_error);
        }
        acked = true;
      }
      else if (acked && (write_ec == std::errc::operation_canceled ||
                         write_ec == std::errc::not_connected)) {
        peer_closing = true;
      }
      else {
        co_return write_ec;
      }
      std::tie(ec, len) = r.value();
    }
    if (ec == std::errc::operation_canceled && len == 0) {
      co_return std::error_code{};
    }
    if (ec) [[unlikely]] {
      co_return ec;
    }
    if (len == 0) {
      co_return std::make_error_code(std::errc::protocol_error);
    }
    cnt[0] += len;
    ELOG_DEBUG << "read data ok:" << len;
  }
  co_return std::error_code{};
}

async_simple::coro::Lazy<std::error_code> echo_client(
    coro_io::ib_socket_t &soc, std::string_view send_view,
    std::stop_token stop) {
  std::string recv_buffer;
  recv_buffer.resize(1);
  std::string_view recv_view = std::string_view{recv_buffer};
  ELOG_INFO << "start echo";
  coro_io::heterogeneous_buffer ib(send_view.size(), config.gpu_id);
#ifdef YLT_ENABLE_CUDA
  coro_io::cuda_copy(ib.data(), ib.gpu_id(), send_view.data(), -1,
                     send_view.size());
#else
  memcpy(ib.data(), send_view.data(), send_view.size());
#endif
  while (!stop.stop_requested()) {
    auto [result, time_out] = co_await async_simple::coro::collectAll<
        async_simple::SignalType::Terminate>(
        async_simple::coro::collectAll(
            coro_io::async_read(soc, recv_view),
            coro_io::async_write(soc, coro_io::data_view{ib})),
        coro_io::sleep_for(10s, soc.get_coro_executor()));

    if (result.hasError() || time_out.hasError()) [[unlikely]] {
      co_return std::make_error_code(std::errc::io_error);
    }
    if (time_out.value()) [[unlikely]] {
      ELOG_WARN << "Time out!";
      co_return std::make_error_code(std::errc::timed_out);
    }
    auto &&[r, s] = result.value();
    if (r.hasError() || s.hasError()) [[unlikely]] {
      co_return std::make_error_code(std::errc::io_error);
    }
    if (r.value().first) [[unlikely]] {
      co_return r.value().first;
    }
    if (s.value().first) [[unlikely]] {
      co_return s.value().first;
    }
    if (s.value().second != send_view.size() || recv_view != "A") [[unlikely]] {
      ELOG_ERROR << "data err";
      co_return std::make_error_code(std::errc::protocol_error);
    }
    cnt[1] += send_view.size();
  }
  co_return std::error_code{};
}

async_simple::coro::Lazy<std::error_code> echo_client_read_some(
    coro_io::ib_socket_t &soc, std::string_view sv, std::stop_token stop) {
  std::string buffer;
  buffer.resize(config.buffer_size);
  coro_io::heterogeneous_buffer ib(sv.size(), config.gpu_id),
      ib2(sv.size(), config.gpu_id);
#ifdef YLT_ENABLE_CUDA
  coro_io::cuda_copy(ib.data(), ib.gpu_id(), sv.data(), -1, sv.size());
#else
  memcpy(ib.data(), sv.data(), sv.size());
#endif
  ELOG_INFO << "start echo";
  while (!stop.stop_requested()) {
    auto [result, time_out] = co_await async_simple::coro::collectAll<
        async_simple::SignalType::Terminate>(
        async_simple::coro::collectAll(
            coro_io::async_read_some(soc, coro_io::data_view{ib2}),
            coro_io::async_write(soc, coro_io::data_view{ib})),
        coro_io::sleep_for(std::chrono::seconds{10}));

    if (result.hasError() || time_out.hasError()) [[unlikely]] {
      co_return std::make_error_code(std::errc::io_error);
    }
    if (time_out.value()) [[unlikely]] {
      ELOG_WARN << "Time out!";
      co_return std::make_error_code(std::errc::timed_out);
    }
    auto &&[r, s] = result.value();
    if (r.hasError() || s.hasError()) [[unlikely]] {
      co_return std::make_error_code(std::errc::io_error);
    }
    if (r.value().first) [[unlikely]] {
      co_return r.value().first;
    }
    if (s.value().first) [[unlikely]] {
      co_return s.value().first;
    }
    char v = '\0';
#ifdef YLT_ENABLE_CUDA
    coro_io::cuda_copy(&v, -1, ib2.data(), ib2.gpu_id(), 1);
#else
    memcpy(&v, ib2.data(), 1);
#endif
    if (v != 'A' || r.value().second == 0 || s.value().second != sv.size())
        [[unlikely]] {
      ELOG_ERROR << "data err";
      co_return std::make_error_code(std::errc::protocol_error);
    }
    else {
      cnt[1] += ib.size();
    }
  }
  co_return std::error_code{};
}

using tcp = asio::ip::tcp;
async_simple::coro::Lazy<std::error_code> run_connection(
    coro_io::ExecutorWrapper<> *executor, std::stop_token stop,
    std::optional<tcp::socket> peer) {
  coro_io::ib_socket_t soc(executor,
                           {.recv_buffer_cnt = (uint16_t)config.recv_buffer_cnt,
                            .send_buffer_cnt = (uint16_t)config.send_buffer_cnt,
                            .device = g_dev});
  auto close_socket = [&soc] {
    soc.close();
  };
  std::optional<std::stop_callback<decltype(close_socket)>> close_on_stop(
      std::in_place, stop, close_socket);
  if (stop.stop_requested()) {
    co_return std::error_code{};
  }
  std::error_code ec;
  if (peer) {
    ec = co_await soc.accept(std::move(*peer));
  }
  else {
    ec = co_await coro_io::async_connect(soc, config.enable_client,
                                         std::to_string(config.port));
    // Finish the current request before closing, even across multiple buffers.
    close_on_stop.reset();
  }
  if (ec) {
    co_return ec;
  }
  ++connect_cnt;
  if (peer) {
    if (config.test_type == 0) {
      ec = co_await echo_connect(soc);
    }
    else {
      ec = co_await echo_connect_read_some(soc);
    }
  }
  else {
    std::string s(config.request_size, 'A');
    if (config.test_type == 0) {
      const uint64_t sz = s.size() - sizeof(uint64_t);
      std::memcpy(s.data(), &sz, sizeof(sz));
      ec = co_await echo_client(soc, s, stop);
    }
    else {
      ec = co_await echo_client_read_some(soc, s, stop);
    }
  }
  --connect_cnt;
  co_return ec;
}

bool is_expected_stop_error(std::error_code ec) {
  // The TCP handshake can return Asio errors that don't match std::errc.
  return !ec || ec == std::errc::operation_canceled ||
         ec == std::errc::not_connected || ec == std::errc::connection_reset ||
         ec == std::errc::connection_aborted ||
         ec == std::errc::connection_refused || ec == std::errc::broken_pipe ||
         ec == asio::error::operation_aborted || ec == asio::error::eof ||
         ec == asio::error::not_connected ||
         ec == asio::error::connection_reset ||
         ec == asio::error::connection_aborted ||
         ec == asio::error::connection_refused ||
         ec == asio::error::broken_pipe ||
         ec == coro_io::make_error_code(IBV_WC_WR_FLUSH_ERR) ||
         ec == coro_io::make_error_code(IBV_WC_RETRY_EXC_ERR) ||
         ec == coro_io::make_error_code(IBV_WC_RNR_RETRY_EXC_ERR);
}

void start_connection(coro_io::ExecutorWrapper<> *executor,
                      std::stop_token stop,
                      std::optional<tcp::socket> peer = std::nullopt) {
  run_connection(executor, stop, std::move(peer))
      .via(executor)
      .start([stop](auto &&result) {
        CHECK_FALSE(result.hasError());
        if (!result.hasError()) {
          if (!stop.stop_requested()) {
            CHECK_MESSAGE(!result.value(), result.value().message());
          }
          else {
            CHECK_MESSAGE(is_expected_stop_error(result.value()),
                          result.value().message());
          }
        }
      });
}

async_simple::coro::Lazy<void> echo_accept(tcp::acceptor &acceptor,
                                           coro_io::io_context_pool &pool,
                                           std::stop_token stop) {
  while (!stop.stop_requested()) {
    auto executor = pool.get_executor();
    tcp::socket peer(executor->get_asio_executor());
    auto ec = co_await coro_io::async_accept(acceptor, peer);
    if (ec) {
      CHECK_MESSAGE(stop.stop_requested(), ec.message());
      co_return;
    }
    start_connection(executor, stop, std::move(peer));
  }
}

TEST_CASE("ib socket pressure test") {
  try {
    struct_json::from_json_file(config, "ib_bench_config.json");
  } catch (...) {
    std::ofstream fs;
    fs.open("ib_bench_config.json");
    std::string s;
    struct_json::to_json(config, s);
    fs << iguana::prettify(s);
  }
  if (config.test_type == 0) {
    REQUIRE(config.request_size > sizeof(uint64_t));
  }
  auto old_s = easylog::logger<>::instance().get_min_severity();
  g_dev = coro_io::ib_device_t::create(
      {.dev_name = config.device_name,
       .buffer_pool_config = {.buffer_size = config.buffer_size,
                              .gpu_id = config.gpu_id}});
  easylog::Severity s;
  if (config.enable_log) {
    s = easylog::Severity::TRACE;
  }
  else {
    s = easylog::Severity::WARN;
  }
  easylog::logger<>::instance().set_min_severity(s);

  auto pool = coro_io::create_io_context_pool(std::min<unsigned>(
      std::thread::hardware_concurrency(), config.concurrency * 2 + 1));
  std::stop_source stop;
  auto listener = pool->get_executor();
  tcp::acceptor acceptor(listener->get_asio_executor());
  if (config.enable_server) {
    acceptor.open(tcp::v4());
    acceptor.set_option(tcp::acceptor::reuse_address(true));
    acceptor.bind({tcp::v4(), static_cast<uint16_t>(config.port)});
    acceptor.listen();
    config.port = acceptor.local_endpoint().port();
    echo_accept(acceptor, *pool, stop.get_token()).via(listener).detach();
  }
  if (!config.enable_client.empty()) {
    for (int i = 0; i < config.concurrency; ++i) {
      start_connection(pool->get_executor(), stop.get_token());
    }
  }
  uint64_t transferred = 0;
  auto &bytes = cnt[config.enable_server ? 0 : 1];
  for (int i = 0; i < config.test_time; ++i) {
    std::this_thread::sleep_for(std::chrono::seconds{1});
    auto c = bytes.exchange(0);
    transferred += c;
    std::cout << "Throughput:" << 8.0 * c / 1000'000'000
              << " Gb/s, alive connection:" << connect_cnt << std::endl;
  }
  stop.request_stop();
  asio::post(listener->get_asio_executor(), [&acceptor] {
    acceptor.close();
  });
  // Drain the connection and QP shutdown callbacks before leaving the test.
  pool->stop();
  g_dev.reset();
  easylog::logger<>::instance().set_min_severity(old_s);
  CHECK(connect_cnt == 0);
  if (config.enable_server && !config.enable_client.empty()) {
    CHECK(transferred > 0);
  }
}