#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include "asio/buffer.hpp"
#include "asio/ip/address.hpp"
#include "asio/ip/address_v4.hpp"
#include "asio/ip/tcp.hpp"
#include "async_simple/Signal.h"
#include "async_simple/coro/Collect.h"
#include "async_simple/coro/Lazy.h"
#include "async_simple/coro/Sleep.h"
#include "async_simple/coro/SyncAwait.h"
#include "doctest.h"
#include "ylt/coro_io/coro_io.hpp"
#include "ylt/coro_io/cuda/cuda_memory.hpp"
#include "ylt/coro_io/data_view.hpp"
#include "ylt/coro_io/ibverbs/ib_buffer.hpp"
#include "ylt/coro_io/ibverbs/ib_device.hpp"
#include "ylt/coro_io/ibverbs/ib_io.hpp"
#include "ylt/coro_io/ibverbs/ib_socket.hpp"
#include "ylt/coro_io/io_context_pool.hpp"
#include "ylt/coro_io/memory_owner.hpp"
#include "ylt/easylog.hpp"
#include "ylt/easylog/record.hpp"
#include "ylt/struct_pack/util.h"

int concurrency = 10;
std::atomic<int> port;

static auto gdr_dev =
    coro_io::ib_device_t::create(coro_io::ib_device_t::config_t{
        .buffer_pool_config{.buffer_size = 8 * 1024, .gpu_id = 0}});

async_simple::coro::Lazy<std::error_code> echo_accept(
    std::vector<std::function<
        async_simple::coro::Lazy<std::error_code>(coro_io::ib_socket_t&)>>
        functions,
    coro_io::ExecutorWrapper<>* executor = coro_io::get_global_executor()) {
  asio::ip::tcp::acceptor acceptor(executor->get_asio_executor());
  std::error_code ec;
  auto address = asio::ip::make_address_v4("0.0.0.0", ec);
  if (ec) [[unlikely]] {
    co_return ec;
  }
  auto endpoint = asio::ip::tcp::endpoint(address, 0);
  acceptor.open(endpoint.protocol(), ec);
  if (ec) [[unlikely]] {
    co_return ec;
  }
  acceptor.set_option(asio::ip::tcp::acceptor::reuse_address(true), ec);
  if (ec) [[unlikely]] {
    co_return ec;
  }
  acceptor.bind(endpoint, ec);
  if (ec) [[unlikely]] {
    co_return ec;
  }
  port = acceptor.local_endpoint().port();
  ELOG_INFO << "port:" << port;
  acceptor.listen(asio::ip::tcp::socket::max_listen_connections, ec);
  if (ec) [[unlikely]] {
    co_return ec;
  }

  ELOG_INFO << "tcp listening port:" << port;
  coro_io::ib_socket_t soc{coro_io::ib_socket_t::config_t{.device = gdr_dev}};
  ec = co_await coro_io::async_accept(acceptor, soc);

  if (ec) [[unlikely]] {
    ELOG_INFO << "accept failed";
    co_return ec;
  }

  ELOG_INFO << "start new connection";
  for (auto& f : functions) {
    ec = co_await std::move(f)(soc);
    if (ec) {
      break;
    }
  }
  co_return ec;
}

async_simple::coro::Lazy<std::error_code> echo_connect(
    std::vector<std::function<
        async_simple::coro::Lazy<std::error_code>(coro_io::ib_socket_t&)>>
        functions,
    coro_io::ExecutorWrapper<>* executor = coro_io::get_global_executor(),
    coro_io::ib_socket_t::config_t config = {.device = gdr_dev}) {
  coro_io::ib_socket_t soc{executor, config};
  ELOG_INFO << "tcp connecting port:" << port;
  auto ec =
      co_await coro_io::async_connect(soc, "127.0.0.1", std::to_string(port));
  if (ec) [[unlikely]] {
    co_return ec;
  }
  ELOG_INFO << "connect over";
  for (auto& f : functions) {
    ec = co_await std::move(f)(soc);
    if (ec) {
      break;
    }
  }
  co_return ec;
}

#define test(func, ...)              \
  [](auto& soc) {                    \
    return func(soc, ##__VA_ARGS__); \
  }

async_simple::coro::Lazy<std::error_code> test_read(coro_io::ib_socket_t& soc,
                                                    std::size_t data_size,
                                                    bool never_run = false) {
  std::string buffer;
  buffer.resize(data_size);
  std::error_code ec;
  std::size_t len;
  ELOG_TRACE << "START READ";
  if (never_run) {
    co_await coro_io::sleep_for(std::chrono::seconds{1000},
                                soc.get_coro_executor());
  }
  std::tie(ec, len) =
      co_await coro_io::async_read(soc, asio::buffer(buffer.data(), data_size));
  if (!ec) {
    CHECK(len == data_size);
    ELOG_TRACE << "len:" << strlen(buffer.data());
    CHECK(strlen(buffer.data()) == data_size);
    CHECK_MESSAGE(buffer == std::string(data_size, 'A'), buffer);
  }
  co_return ec;
}

async_simple::coro::Lazy<std::error_code> test_read_some(
    coro_io::ib_socket_t& soc, std::size_t data_size,
    std::size_t got_size = 0) {
  std::string buffer;
  buffer.resize(data_size);
  std::error_code ec;
  std::size_t len;
  ELOG_TRACE << "START READ SOME";
  std::tie(ec, len) = co_await coro_io::async_read_some(
      soc, asio::buffer(buffer.data(), buffer.size()));
  if (!ec) {
    auto sz = std::min<std::size_t>(data_size, soc.get_buffer_size());
    if (got_size != 0) {
      sz = got_size;
    }
    CHECK(len == sz);
    CHECK(std::string_view{buffer.data(), len} == std::string(sz, 'A'));
  }
  co_return ec;
}

async_simple::coro::Lazy<std::error_code> test_write(coro_io::ib_socket_t& soc,
                                                     std::size_t data_size,
                                                     bool never_run = false) {
  std::string buffer;
  buffer.resize(data_size, 'A');
  std::error_code ec;
  std::size_t len;
  ELOG_TRACE << "START WRITE";
  if (never_run) {
    co_await coro_io::sleep_for(std::chrono::seconds{1000},
                                soc.get_coro_executor());
  }
  std::tie(ec, len) = co_await coro_io::async_write(
      soc, asio::buffer(buffer.data(), data_size));
  if (!ec) {
    CHECK(len == data_size);
  }
  co_return ec;
}

async_simple::coro::Lazy<std::error_code> test_close(
    coro_io::ib_socket_t& soc) {
  soc.close();
  co_return std::error_code{};
}

async_simple::coro::Lazy<std::error_code> write_iov(coro_io::ib_socket_t& soc,
                                                    std::size_t data_size,
                                                    std::size_t iov_size) {
  std::vector<std::string> buffer;
  buffer.resize(iov_size);
  for (auto& e : buffer) e.resize(data_size, 'A');
  std::error_code ec;
  std::size_t len;
  ELOG_TRACE << "START WRITE iov(size:" << iov_size << ")";
  std::tie(ec, len) = co_await coro_io::async_write(soc, buffer);
  if (!ec) {
    CHECK(len == data_size * iov_size);
  }
  co_return ec;
}

async_simple::coro::Lazy<std::error_code> read_iov(coro_io::ib_socket_t& soc,
                                                   std::size_t data_size,
                                                   std::size_t iov_size) {
  std::vector<std::string> buffer;
  buffer.resize(iov_size);
  for (auto& e : buffer) e.resize(data_size);
  std::error_code ec;
  std::size_t len;
  ELOG_TRACE << "START READ iov(size:" << iov_size << ")";
  std::tie(ec, len) = co_await coro_io::async_read(soc, buffer);
  if (!ec) {
    CHECK(len == data_size * iov_size);
    for (auto& e : buffer) {
      CHECK(std::string_view{e.data(), data_size} ==
            std::string(data_size, 'A'));
    }
  }
  co_return ec;
}
TEST_CASE("test socket close") {
  ELOG_INFO << "start test socket close";
  auto result = async_simple::coro::syncAwait(collectAll(
      echo_accept({test(test_read, 16)}), echo_connect({test(test_close)})));
  auto& ec1 = std::get<0>(result);
  auto& ec2 = std::get<1>(result);
  CHECK_MESSAGE(ec1.value(), ec1.value().message());
  CHECK_MESSAGE(!ec2.value(), ec2.value().message());
}

TEST_CASE("CUDA checks report the first error exactly once") {
  int calls = 0;
  auto operation = [&] {
    return ++calls == 1 ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS;
  };
  try {
    YLT_CHECK_CUDA_ERR(operation());
    FAIL("CUDA error was ignored");
  } catch (const std::runtime_error& e) {
    auto expected = "code " + std::to_string(CUDA_ERROR_INVALID_VALUE);
    CHECK(std::string_view(e.what()).find(expected) != std::string_view::npos);
  }
  CHECK(calls == 1);
  CHECK_THROWS_AS(YLT_CHECK_CUDA_ERR(CUDA_ERROR_DEINITIALIZED),
                  std::runtime_error);
  CHECK_NOTHROW(coro_io::detail::log_cuda_cleanup_error(CUDA_SUCCESS));
  CHECK_NOTHROW(
      coro_io::detail::log_cuda_cleanup_error(CUDA_ERROR_DEINITIALIZED));
  CHECK_NOTHROW(
      coro_io::detail::log_cuda_cleanup_error(CUDA_ERROR_INVALID_VALUE));
}

TEST_CASE("failed GPU copies preserve the received packet and send space") {
  auto retry = [](coro_io::ib_socket_t& soc)
      -> async_simple::coro::Lazy<std::error_code> {
    coro_io::data_view invalid{reinterpret_cast<char*>(1), 1, 0};
    memory_owner_t buffer(256, 0);
    REQUIRE(soc.remain_read_buffer_size() == 0);
    auto failed_read = co_await coro_io::async_read(soc, invalid).coAwaitTry();
    REQUIRE_THROWS_AS(failed_read.value(), std::runtime_error);
    // Even a one-byte read must preserve the entire packet on failure.
    REQUIRE(soc.remain_read_buffer_size() == buffer.size());
    auto [ec, len] = co_await coro_io::async_read(soc, buffer);
    if (ec) {
      co_return ec;
    }
    REQUIRE(len == buffer.size());
    CHECK(soc.remain_read_buffer_size() == 0);
    std::string data(buffer.size(), '\0');
    coro_io::cuda_copy(data.data(), -1, buffer.data(), buffer.gpu_id(), len);
    CHECK(data == std::string(buffer.size(), 'A'));

    // Exceed the inline limit and fail on the second SGE.
    std::array<coro_io::data_view, 2> parts{
        coro_io::data_view{std::string_view{data}, -1}, invalid};
    auto space = soc.get_free_send_buffer_size();
    auto failed_write = co_await coro_io::async_write(soc, parts).coAwaitTry();
    REQUIRE_THROWS_AS(failed_write.value(), std::runtime_error);
    CHECK(soc.get_free_send_buffer_size() == space);
    co_return co_await test_write(soc, 257);
  };

  using config_t = coro_io::ib_socket_t::config_t;
  for (const auto& config : {config_t{}, config_t{.device = gdr_dev}}) {
    auto [result, timeout] = async_simple::coro::syncAwait(
        collectAll<async_simple::SignalType::Terminate>(
            collectAll(
                echo_accept({test(test_write, 256), test(test_read, 257)}),
                echo_connect({retry}, coro_io::get_global_executor(), config)),
            coro_io::sleep_for(std::chrono::seconds{5})));
    REQUIRE_MESSAGE(!timeout.value(), "GPU copy retry timed out");
    auto& [server, client] = result.value();
    CHECK(!server.value());
    CHECK(!client.value());
  }
}

TEST_CASE("test small GPU writes and combined send") {
  auto send = [](coro_io::ib_socket_t& soc)
      -> async_simple::coro::Lazy<std::error_code> {
    if (soc.get_gpu_id() >= 0) {
      CHECK(soc.get_raw_state()->max_inline_send_limit_ == 0);
    }
    memory_owner_t buffer(256, 0);
    std::string data(buffer.size(), 'A');
    coro_io::cuda_copy(buffer.data(), buffer.gpu_id(), data.data(), -1,
                       data.size());
    coro_io::data_view first(buffer.data(), 64, buffer.gpu_id());
    auto [ec, len] = co_await coro_io::async_write(soc, first);
    if (ec) {
      co_return ec;
    }
    CHECK(len == first.size());
    // The only send slot is still occupied on this executor. The next write
    // must use the combine buffer before it can suspend.
    CHECK(soc.sent_request_count() == 1);
    std::tie(ec, len) = co_await coro_io::async_write(soc, buffer);
    CHECK(len == buffer.size());
    co_return ec;
  };

  auto read_tail = [](coro_io::ib_socket_t& soc)
      -> async_simple::coro::Lazy<std::error_code> {
    // The first byte was read into host memory. Consume the rest on GPU.
    memory_owner_t tail(256, 0);
    REQUIRE(soc.remain_read_buffer_size() == tail.size());
    if (soc.get_gpu_id() < 0) {
      // A failed host-to-device copy must leave the entire tail for retry.
      auto failed =
          co_await soc
              .consume(reinterpret_cast<char*>(1), tail.size(), tail.gpu_id())
              .coAwaitTry();
      REQUIRE_THROWS_AS(failed.value(), std::runtime_error);
      REQUIRE(soc.remain_read_buffer_size() == tail.size());
    }
    auto [ec, len] = co_await coro_io::async_read(soc, tail);
    if (!ec) {
      CHECK(len == tail.size());
      CHECK(soc.remain_read_buffer_size() == 0);
      std::string data(tail.size(), '\0');
      coro_io::cuda_copy(data.data(), -1, tail.data(), tail.gpu_id(),
                         tail.size());
      CHECK(data == std::string(tail.size(), 'A'));
    }
    co_return ec;
  };

  for (auto device : {gdr_dev, coro_io::get_global_ib_device()}) {
    auto executor = coro_io::get_global_executor();
    // Wait for the peer's reply so the completion callback must flush the
    // combined data before shutdown.
    auto [result, timeout] = async_simple::coro::syncAwait(
        collectAll<async_simple::SignalType::Terminate>(
            collectAll(
                echo_accept({test(test_read_some, 64),
                             test(test_read_some, 256), test(test_write, 257)}),
                echo_connect({send, test(test_read, 1), read_tail}, executor,
                             {.send_buffer_cnt = 1, .device = device})),
            coro_io::sleep_for(std::chrono::seconds{5})));
    REQUIRE_MESSAGE(!timeout.value(), "combined send timed out");
    auto& [ec1, ec2] = result.value();
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
}

TEST_CASE("test socket io") {
  ELOG_INFO << "start echo server & client";
  {
    ELOG_WARN << "test read/write fix size, least than rdma "
                 "buffer";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read, 16)}),
                   echo_connect({test(test_write, 16)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read/write fix size, bigger than rdma "
                 "buffer";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read, 9 * 1024)}),
                   echo_connect({test(test_write, 9 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read/write fix size, very bigger than rdma "
                 "buffer";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read, 35 * 1024)}),
                   echo_connect({test(test_write, 35 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read bigger than write";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read, 7 * 1024)}),
                   echo_connect({test(test_write, 4 * 1024),
                                 test(test_write, 3 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read bigger than write & bigger than buffer size";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({test(test_read, 35 * 1024)}),
        echo_connect({test(test_write, 7 * 1024), test(test_write, 2 * 1024),
                      test(test_write, 26 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read iov bigger than write";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(read_iov, 1 * 1024, 7)}),
                   echo_connect({test(test_write, 4 * 1000),
                                 test(test_write, 7 * 1024 - 4 * 1000)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read iov bigger than write & bigger than buffer size";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({test(read_iov, 12 * 1024, 3)}),
        echo_connect({test(test_write, 7 * 1024), test(test_write, 2 * 1024),
                      test(test_write, 27 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read_some & write with same size";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read_some, 7 * 1024)}),
                   echo_connect({test(test_write, 7 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read_some & read/write";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read_some, 3 * 1024),
                                test(test_read, 9 * 1024)}),
                   echo_connect({test(test_write, 12 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read_some & read/write with small data";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read_some, 3 * 1024),
                                test(test_read, 2 * 1024)}),
                   echo_connect({test(test_write, 5 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read_some over buffer size";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read_some, 11 * 1024),
                                test(test_read, 9 * 1024)}),
                   echo_connect({test(test_write, 17 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read_some bigger than write size";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read_some, 7 * 1024, 3 * 1024),
                                test(test_read, 4 * 1024)}),
                   echo_connect({test(test_write, 3 * 1024),
                                 test(test_write, 4 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read_some size is >= buffer size";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read_some, 9 * 1024),
                                test(test_read, 4 * 1024)}),
                   echo_connect({test(test_write, 12 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test write iov";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read, 3 * 1024)}),
                   echo_connect({test(write_iov, 1 * 1024, 3)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test write iov multi sge";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read, 20 * 1024)}),
                   echo_connect({test(write_iov, 5 * 1024, 4)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test write iov over buffer size";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(test_read, 36 * 1024)}),
                   echo_connect({test(write_iov, 9 * 1024, 4)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }

  {
    ELOG_WARN << "test read iov";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(read_iov, 1 * 1024, 3)}),
                   echo_connect({test(test_write, 3 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read iov multi sge";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(read_iov, 5 * 1024, 4)}),
                   echo_connect({test(test_write, 20 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read iov multi sge bigger";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({test(read_iov, 9 * 1024, 4)}),
                   echo_connect({test(test_write, 36 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read smaller than write";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({test(test_read, 7 * 1024), test(test_read, 1 * 1024)}),
        echo_connect({test(test_write, 8 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read smaller than write with bigger data";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({test(test_read, 2 * 1024), test(test_read, 17 * 1024),
                     test(test_read, 11 * 1024)}),
        echo_connect({test(test_write, 30 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test read time out";
    auto result = async_simple::coro::syncAwait(
        collectAll<async_simple::SignalType::Terminate>(
            collectAll(echo_accept({test(test_read, 2 * 1024)}),
                       echo_connect({test(test_write, 2 * 1024, true)})),
            coro_io::sleep_for(std::chrono::milliseconds{100})));
    auto& ec1 = std::get<0>(std::get<0>(result).value());
    auto& ec3 = std::get<1>(result);
    CHECK_MESSAGE(ec1.value(), ec1.value().message());
    CHECK_MESSAGE(ec3.value(), "time out failed");
  }
  {
    ELOG_WARN << "test write time out";
    auto result = async_simple::coro::syncAwait(
        collectAll<async_simple::SignalType::Terminate>(
            collectAll(echo_accept({test(test_read, 2 * 1024, true)}),
                       echo_connect({test(test_write, 2 * 1024)})),
            coro_io::sleep_for(std::chrono::milliseconds{500})));

    auto& ec1 = std::get<0>(std::get<0>(result).value());
    auto& ec2 = std::get<1>(std::get<0>(result).value());
    auto& ec3 = std::get<1>(result);
    CHECK_MESSAGE(ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    CHECK_MESSAGE(ec3.value(), "time out failed");
  }
  ELOG_WARN << "memory size:"
            << coro_io::ib_buffer_pool_t::global_memory_usage();
}

TEST_CASE("test socket io with executor") {
  ELOG_WARN << "test socket io with executor";
  {
    auto executor = coro_io::get_global_executor();
    auto executor2 = coro_io::get_global_executor();
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({test(test_read, 350 * 1024)}, executor).via(executor),
        echo_connect({test(test_write, 350 * 1024)}, executor2)
            .via(executor2)));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
}

async_simple::coro::Lazy<std::error_code> rpc_like_recv(
    coro_io::ib_socket_t& soc) {
  std::size_t size;
  std::string body;
  std::error_code ec;
  std::size_t len;
  std::tie(ec, len) =
      co_await coro_io::async_read(soc, asio::buffer(&size, sizeof(size)));
  if (ec) {
    co_return ec;
  }
  CHECK(len == sizeof(size));
  ELOG_WARN << "got size:" << size;
  struct_pack::detail::resize(body, size);
  std::tie(ec, len) = co_await coro_io::async_read(soc, body);
  if (!ec) {
    CHECK(len == size);
    CHECK(body == std::string(size, 'A'));
  }
  co_return ec;
}

async_simple::coro::Lazy<std::error_code> rpc_like_send(
    coro_io::ib_socket_t& soc, std::size_t body_sz) {
  std::string body;
  body.resize(body_sz + sizeof(std::size_t), 'A');
  auto sz = body_sz;
  memcpy(body.data(), &sz, sizeof(sz));
  std::error_code ec;
  std::size_t len;
  std::tie(ec, len) = co_await coro_io::async_write(soc, body);
  if (!ec) {
    CHECK(len == body.size());
  }
  co_return ec;
}

TEST_CASE("test rpc-like io") {
  ELOG_WARN << "test rpc-like io";
  {
    ELOG_WARN << "test small size";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({rpc_like_recv}),
                   echo_connect({test(rpc_like_send, 5 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    ELOG_WARN << "memory size:"
              << coro_io::ib_buffer_pool_t::global_memory_usage();
  }
  {
    ELOG_WARN << "test medium size";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({rpc_like_recv}),
                   echo_connect({test(rpc_like_send, 50 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    ELOG_WARN << "memory size:"
              << coro_io::ib_buffer_pool_t::global_memory_usage();
  }
  {
    ELOG_WARN << "test large size";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({rpc_like_recv}),
                   echo_connect({test(rpc_like_send, 2 * 1024 * 1024 + 10)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    ELOG_WARN << "memory size:"
              << coro_io::ib_buffer_pool_t::global_memory_usage();
  }
  {
    ELOG_WARN << "test corner case";
    auto result = async_simple::coro::syncAwait(
        collectAll(echo_accept({rpc_like_recv}),
                   echo_connect({test(rpc_like_send, 8 * 1024 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    ELOG_WARN << "memory size:"
              << coro_io::ib_buffer_pool_t::global_memory_usage();
  }
}

async_simple::coro::Lazy<std::error_code> rpc_like_recv_gpu_attachment(
    coro_io::ib_socket_t& soc) {
  std::size_t size;
  std::array<coro_io::data_view, 2> body_and_attachment;
  std::string body;
  std::error_code ec;
  std::size_t len;
  std::tie(ec, len) =
      co_await coro_io::async_read(soc, asio::buffer(&size, sizeof(size)));
  if (ec) {
    co_return ec;
  }
  CHECK(len == sizeof(size));
  ELOG_WARN << "got size:" << size;
  struct_pack::detail::resize(body, size / 2);
  body_and_attachment[0] = {std::string_view{body}, -1};
  auto cuda_mem = coro_io::cuda_malloc(size / 2, soc.get_gpu_id());
  body_and_attachment[1] = {std::string_view{(char*)cuda_mem, size / 2},
                            soc.get_gpu_id()};
  std::tie(ec, len) = co_await coro_io::async_read(soc, body_and_attachment);
  if (!ec) {
    CHECK(len == size);
    CHECK(body == std::string(size / 2, 'A'));
    coro_io::cuda_copy(body.data(), -1, (void*)body_and_attachment[1].data(),
                       soc.get_gpu_id(), size / 2);
    CHECK(body == std::string(size / 2, 'A'));
  }
  co_return ec;
}

async_simple::coro::Lazy<std::error_code> rpc_like_send_gpu_attachment(
    coro_io::ib_socket_t& soc, std::size_t body_sz) {
  std::array<coro_io::data_view, 2> body_and_attachment;
  std::string body;
  body.resize(sizeof(std::size_t));
  auto sz = body_sz;
  memcpy(body.data(), &sz, sizeof(sz));
  std::error_code ec;
  std::size_t len;
  body_and_attachment[0] = {std::string_view{body}, -1};
  auto cuda_mem = coro_io::cuda_malloc(body_sz, soc.get_gpu_id());
  std::string tmp(body_sz, 'A');
  coro_io::cuda_copy((void*)cuda_mem, soc.get_gpu_id(), tmp.data(), -1,
                     body_sz);
  body_and_attachment[1] = {std::string_view{(char*)cuda_mem, body_sz},
                            soc.get_gpu_id()};
  std::tie(ec, len) = co_await coro_io::async_write(soc, body_and_attachment);
  if (!ec) {
    CHECK(len == body_sz + sizeof(std::size_t));
  }
  co_return ec;
}

TEST_CASE("test rpc-like io with gpu attachment") {
  ELOG_WARN << "test rpc-like io with gpu attachment";
  {
    ELOG_WARN << "test small size";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({rpc_like_recv_gpu_attachment}),
        echo_connect({test(rpc_like_send_gpu_attachment, 5 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    ELOG_WARN << "memory size:"
              << coro_io::ib_buffer_pool_t::global_memory_usage();
  }
  {
    ELOG_WARN << "test medium size";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({rpc_like_recv_gpu_attachment}),
        echo_connect({test(rpc_like_send_gpu_attachment, 50 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    ELOG_WARN << "memory size:"
              << coro_io::ib_buffer_pool_t::global_memory_usage();
  }
  {
    ELOG_WARN << "test large size";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({rpc_like_recv_gpu_attachment}),
        echo_connect(
            {test(rpc_like_send_gpu_attachment, 2 * 1024 * 1024 + 10)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    ELOG_WARN << "memory size:"
              << coro_io::ib_buffer_pool_t::global_memory_usage();
  }
  {
    ELOG_WARN << "test corner case";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({rpc_like_recv_gpu_attachment}),
        echo_connect({test(rpc_like_send_gpu_attachment, 8 * 1024 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
    ELOG_WARN << "memory size:"
              << coro_io::ib_buffer_pool_t::global_memory_usage();
  }
}