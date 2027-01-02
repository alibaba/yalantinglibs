#include <array>
#include <chrono>
#include <cmath>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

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
#include "ylt/coro_io/ibverbs/ib_buffer.hpp"
#include "ylt/coro_io/ibverbs/ib_io.hpp"
#include "ylt/coro_io/ibverbs/ib_socket.hpp"
#include "ylt/coro_io/io_context_pool.hpp"
#include "ylt/easylog.hpp"
#include "ylt/easylog/record.hpp"
#include "ylt/struct_pack/util.h"

using echo_steps =
    std::vector<std::function<async_simple::coro::Lazy<std::error_code>(
        coro_io::ib_socket_t&)>>;

struct echo_fixture {
  coro_io::ExecutorWrapper<>* executor = coro_io::get_global_executor();
  // Bind and listen before either coroutine can be scheduled.
  asio::ip::tcp::acceptor acceptor{executor->get_asio_executor(),
                                   {asio::ip::address_v4::loopback(), 0}};
  const uint16_t port = acceptor.local_endpoint().port();
  uint16_t send_buffer_cnt = 4;

  async_simple::coro::Lazy<std::error_code> echo_accept(echo_steps functions);
  async_simple::coro::Lazy<std::error_code> echo_connect(
      echo_steps functions, coro_io::ExecutorWrapper<>* client_executor =
                                coro_io::get_global_executor());
};

async_simple::coro::Lazy<std::error_code> echo_fixture::echo_accept(
    echo_steps functions) {
  coro_io::ib_socket_t soc{executor};
  auto ec = co_await coro_io::async_accept(acceptor, soc);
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

async_simple::coro::Lazy<std::error_code> echo_fixture::echo_connect(
    echo_steps functions, coro_io::ExecutorWrapper<>* client_executor) {
  coro_io::ib_socket_t soc{
      client_executor,
      coro_io::ib_socket_t::config_t{.send_buffer_cnt = send_buffer_cnt}};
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

TEST_CASE("RTR preserves the device port for a global route") {
  ibv_qp_attr attr{};
  ibv_gid dgid{};
  coro_io::detail::set_rtr_route(attr, 2, 0, dgid.raw);
  CHECK(attr.ah_attr.is_global == 1);
  CHECK(attr.ah_attr.port_num == 2);
}

TEST_CASE("close during the accept handshake reply cancels accept") {
  using tcp = asio::ip::tcp;
  using clock = std::chrono::steady_clock;
  asio::io_context ctx;
  coro_io::ExecutorWrapper<> executor(ctx.get_executor());
  tcp::acceptor acceptor(ctx, {asio::ip::address_v4::loopback(), 0});
  std::array endpoints{acceptor.local_endpoint()};
  coro_io::ib_socket_t server(&executor), client(&executor);
  std::optional<std::error_code> accept_ec, connect_ec;

  acceptor.async_accept([&](std::error_code ec, tcp::socket peer_tcp) {
    REQUIRE_FALSE(ec);
    server.accept(std::move(peer_tcp)).start([&](auto&& result) {
      accept_ec = result.value();
    });
  });
  client.connect(endpoints).start([&](auto&& result) {
    connect_ec = result.value();
  });

  // init_fd() precedes the asynchronous handshake reply. Keep its completion
  // queued until close() has marked the socket closed.
  const auto deadline = clock::now() + std::chrono::seconds{10};
  while (!server.is_open() && !accept_ec) {
    REQUIRE(ctx.run_one_for(deadline - clock::now()) == 1);
  }
  REQUIRE(server.is_open());
  REQUIRE_FALSE(accept_ec.has_value());
  server.close();
  while (!accept_ec || !connect_ec) {
    REQUIRE(ctx.run_one_for(deadline - clock::now()) == 1);
  }
  CHECK(*accept_ec == std::errc::operation_canceled);
  CHECK_FALSE(server.is_open());
  client.close();
  ctx.run_for(deadline - clock::now());
  CHECK(ctx.stopped());
}

TEST_CASE("close during the connect handshake cancels connect") {
  using tcp = asio::ip::tcp;
  asio::io_context ctx;
  coro_io::ExecutorWrapper<> executor(ctx.get_executor());
  tcp::acceptor acceptor(ctx, {asio::ip::address_v4::loopback(), 0});
  coro_io::ib_socket_t client(&executor);
  auto* state = client.get_raw_state();
  std::optional<std::error_code> connect_ec;
  auto start_handshake = [&] {
    client.connect_impl().start([&](auto&& result) {
      connect_ec = result.value();
    });
  };

  state->soc_.async_connect(acceptor.local_endpoint(), [&](std::error_code ec) {
    REQUIRE_FALSE(ec);
    SUBCASE("close before QP initialization") {
      client.close();
      start_handshake();
      CHECK(state->qp_ == nullptr);
    }
    SUBCASE("close before the handshake write completion runs") {
      start_handshake();
      REQUIRE_FALSE(connect_ec.has_value());
      client.close();
    }
  });
  ctx.run_for(std::chrono::seconds{10});
  REQUIRE(connect_ec.has_value());
  CHECK_MESSAGE(*connect_ec == std::errc::operation_canceled,
                connect_ec->message());
  CHECK(ctx.stopped());
}

TEST_CASE("cancel on an open socket cancels a pending read") {
  using tcp = asio::ip::tcp;
  using clock = std::chrono::steady_clock;
  asio::io_context ctx;
  coro_io::ExecutorWrapper<> executor(ctx.get_executor());
  tcp::acceptor acceptor(ctx, {asio::ip::address_v4::loopback(), 0});
  std::array endpoints{acceptor.local_endpoint()};
  coro_io::ib_socket_t server(&executor), client(&executor);
  std::optional<std::error_code> accept_ec, connect_ec, read_ec;

  coro_io::async_accept(acceptor, server).start([&](auto&& result) {
    accept_ec = result.value();
  });
  client.connect(endpoints).start([&](auto&& result) {
    connect_ec = result.value();
  });
  const auto deadline = clock::now() + std::chrono::seconds{10};
  while (!accept_ec || !connect_ec) {
    REQUIRE(ctx.run_one_for(deadline - clock::now()) == 1);
  }
  REQUIRE_FALSE(*accept_ec);
  REQUIRE_FALSE(*connect_ec);

  test_read(server, 1).start([&](auto&& result) {
    read_ec = result.value();
  });
  // Run the read on the socket's executor while the peer stays idle.
  ctx.poll();
  REQUIRE(server.is_open());
  REQUIRE_FALSE(read_ec.has_value());
  server.cancel();
  client.cancel();

  ctx.run_for(deadline - clock::now());
  REQUIRE(read_ec.has_value());
  CHECK_MESSAGE(*read_ec == std::errc::operation_canceled, read_ec->message());
  CHECK(ctx.stopped());
}

TEST_CASE_FIXTURE(echo_fixture, "test socket close") {
  ELOG_INFO << "start test socket close";
  auto result = async_simple::coro::syncAwait(collectAll(
      echo_accept({test(test_read, 16)}), echo_connect({test(test_close)})));
  auto& ec1 = std::get<0>(result);
  auto& ec2 = std::get<1>(result);
  CHECK_MESSAGE(ec1.value(), ec1.value().message());
  CHECK_MESSAGE(!ec2.value(), ec2.value().message());
}

TEST_CASE("post_send after close") {
  coro_io::ib_socket_t soc;
  auto state = soc.get_raw_state();
  // Create a real QP without a peer so shutdown cannot flush the pending send.
  ibv_qp_init_attr attr{};
  attr.send_cq = attr.recv_cq = state->cq_.get();
  attr.qp_type = IBV_QPT_RC;
  attr.cap = soc.get_config().cap;
  attr.cap.max_inline_data = 0;
  state->qp_.reset(ibv_create_qp(state->device_->pd(), &attr));
  REQUIRE(state->qp_ != nullptr);
  auto buffer = soc.get_send_buffer_view();
  REQUIRE(buffer.has_value());

  SUBCASE("the callback receives cancellation and zero bytes") {
    buffer->length = 1;
    soc.close();

    std::promise<std::pair<std::error_code, std::size_t>> completion;
    auto result = completion.get_future();
    soc.post_send(*buffer, [&](auto res) {
      completion.set_value(res);
    });

    REQUIRE(result.wait_for(std::chrono::seconds{1}) ==
            std::future_status::ready);
    auto [ec, len] = result.get();
    CHECK(ec == std::errc::operation_canceled);
    CHECK(len == 0);
  }

  SUBCASE("a combined send wakes the waiting writer") {
    // One send is in flight and a small message is buffered for its callback.
    state->send_cb_.push(
        coro_io::detail::async_send_callback_helper{{}, {}, state});
    soc.consume_send_buffer(1);

    std::promise<std::error_code> completion;
    auto result = completion.get_future();
    soc.waiting_write_over().start([&](auto&& ec) {
      completion.set_value(ec.value());
    });
    REQUIRE(state->wait_promise_.has_value());

    // Deliver the first send's successful completion only after close.
    soc.close();
    state->resume({{}, 1}, state->send_cb_.pop());

    if (result.wait_for(std::chrono::seconds{1}) ==
        std::future_status::timeout) {
      state->wake_up_if_is_waiting(std::make_error_code(std::errc::timed_out));
      FAIL("waiting_write_over did not resume after the combined send");
    }
    CHECK(result.get() == std::errc::operation_canceled);
    CHECK(state->send_buffer_data_size_ == 0);
    CHECK(state->send_queue_.size() == 1);
  }
  CHECK(soc.sent_request_count() == 0);
}

TEST_CASE_FIXTURE(echo_fixture, "test socket io") {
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
    echo_fixture fixture;
    auto result = async_simple::coro::syncAwait(
        collectAll<async_simple::SignalType::Terminate>(
            collectAll(
                fixture.echo_accept({test(test_read, 2 * 1024)}),
                fixture.echo_connect({test(test_write, 2 * 1024, true)})),
            coro_io::sleep_for(std::chrono::milliseconds{100})));
    auto& ec1 = std::get<0>(std::get<0>(result).value());
    auto& ec3 = std::get<1>(result);
    CHECK_MESSAGE(ec1.value(), ec1.value().message());
    CHECK_MESSAGE(ec3.value(), "time out failed");
  }
  {
    ELOG_WARN << "test write time out";
    echo_fixture fixture;
    auto result = async_simple::coro::syncAwait(
        collectAll<async_simple::SignalType::Terminate>(
            collectAll(fixture.echo_accept({test(test_read, 2 * 1024, true)}),
                       fixture.echo_connect({test(test_write, 2 * 1024)})),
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

TEST_CASE_FIXTURE(echo_fixture, "test socket io with executor") {
  ELOG_WARN << "test socket io with executor";
  auto executor2 = coro_io::get_global_executor();
  auto [result, timer] = async_simple::coro::syncAwait(
      collectAll<async_simple::SignalType::Terminate>(
          collectAll(echo_accept({test(test_read, 350 * 1024)}).via(executor),
                     echo_connect({test(test_write, 350 * 1024)}, executor2)
                         .via(executor2)),
          coro_io::sleep_for(std::chrono::seconds{10}, executor)));
  REQUIRE_MESSAGE(!timer.value(), "executor socket test timed out");
  auto& [ec1, ec2] = result.value();
  CHECK_MESSAGE(!ec1.value(), ec1.value().message());
  CHECK_MESSAGE(!ec2.value(), ec2.value().message());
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

TEST_CASE_FIXTURE(echo_fixture, "test rpc-like io") {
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

TEST_CASE_FIXTURE(echo_fixture, "test small package combine write") {
  send_buffer_cnt = 2;
  {
    ELOG_WARN << "test small package combine write1";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({test(test_read_some, 3 * 1024),
                     test(test_read_some, 3 * 1024),
                     test(test_read_some, 6 * 1024)}),
        echo_connect({test(test_write, 3 * 1024), test(test_write, 3 * 1024),
                      test(test_write, 3 * 1024),
                      test(test_write, 3 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test small package combine write2";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept({test(test_read_some, 3 * 1024),
                     test(test_read_some, 8 * 1024),
                     test(test_read_some, 6 * 1024)}),
        echo_connect({test(test_write, 3 * 1024), test(test_write, 11 * 1024),
                      test(test_write, 3 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
  {
    ELOG_WARN << "test small package combine write3";
    auto result = async_simple::coro::syncAwait(collectAll(
        echo_accept(
            {test(test_read_some, 8 * 1024), test(test_read_some, 8 * 1024),
             test(test_read_some, 8 * 1024), test(test_read_some, 8 * 1024)}),
        echo_connect(
            {test(test_write, 19 * 1024), test(test_write, 13 * 1024)})));
    auto& ec1 = std::get<0>(result);
    auto& ec2 = std::get<1>(result);
    CHECK_MESSAGE(!ec1.value(), ec1.value().message());
    CHECK_MESSAGE(!ec2.value(), ec2.value().message());
  }
}