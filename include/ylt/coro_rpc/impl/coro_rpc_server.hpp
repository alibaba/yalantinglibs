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
#pragma once
#include <async_simple/coro/Lazy.h>

#include <asio/dispatch.hpp>
#include <asio/error_code.hpp>
#include <asio/io_context.hpp>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <ylt/easylog.hpp>

#include "asio/ip/tcp.hpp"
#include "async_simple/Common.h"
#include "async_simple/Promise.h"
#include "async_simple/coro/Collect.h"
#include "async_simple/util/move_only_function.h"
#include "common_service.hpp"
#include "coro_connection.hpp"
#include "ylt/coro_io/coro_io.hpp"
#include "ylt/coro_io/io_context_pool.hpp"
#ifdef YLT_ENABLE_ND
#include "ylt/coro_rpc/impl/nd_server_acceptor.hpp"
#endif
#include "ylt/coro_io/server_acceptor.hpp"
#ifdef YLT_ENABLE_URMA
#include "ylt/coro_io/urma/urma_rpc_env.hpp"
#endif
#include "ylt/coro_rpc/impl/errno.h"
#include "ylt/coro_rpc/impl/expected.hpp"
namespace coro_rpc {
/*!
 * ```cpp
 * #include <ylt/coro_rpc/coro_rpc_server.hpp>
 * inline std::string hello_coro_rpc() { return "hello coro_rpc"; }
 * int main(){
 *   register_handler<hello_coro_rpc>();
 *   coro_rpc_server server(std::thread::hardware_concurrency(), 9000);
 *   server.start();
 *   return 0;
 * }
 * ```
 */

template <typename server_config>
class coro_rpc_server_base {
  //!< Server state
  enum class stat {
    init = 0,  // server hasn't started/stopped.
    started,   // server is started
    stop       // server is stopping/stopped
  };

  void add_acceptor(std::string_view address, uint16_t port,
                    bool ipv6_dual_stack = false) {
    auto acc = std::make_unique<coro_io::tcp_server_acceptor>(address, port);
    acc->set_ipv6_dual_stack(ipv6_dual_stack);
    acceptors_.push_back(std::move(acc));
  }

  void init_acceptors(std::string_view address, uint16_t port) {
    auto parsed = coro_io::detail::parse_listen_address(address, port);
#if defined(__linux__)
    asio::error_code ec;
    asio::io_context ctx;
    if (auto endpoint = coro_io::detail::resolve_listen_endpoint(
            ctx.get_executor(), parsed.address, parsed.port, ec);
        endpoint &&
        coro_io::detail::should_create_dual_stack_acceptor(*endpoint)) {
      add_acceptor(parsed.address, parsed.port, true);
      if (parsed.port > 0) {
        add_acceptor("0.0.0.0", parsed.port);
        ELOG_INFO << "Dual-stack: added IPv4 acceptor on 0.0.0.0:"
                  << parsed.port;
      }
      return;
    }
#endif
    add_acceptor(parsed.address, parsed.port);
  }

  coro_rpc::err_code map_listen_error(coro_io::listen_errc ec) const noexcept {
    switch (ec) {
      case coro_io::listen_errc::address_in_used:
        return coro_rpc::err_code{coro_rpc::errc::address_in_used};
      case coro_io::listen_errc::bad_address:
        return coro_rpc::err_code{coro_rpc::errc::bad_address};
      case coro_io::listen_errc::open_error:
        return coro_rpc::err_code{coro_rpc::errc::open_error};
      case coro_io::listen_errc::listen_error:
        return coro_rpc::err_code{coro_rpc::errc::listen_error};
      default:
        return coro_rpc::err_code{coro_rpc::errc::io_error};
    }
  }

 public:
  /*!
   * TODO: add doc
   * @param thread_num the number of io_context.
   * @param port the server port to listen.
   * @param listen address of server
   * @param conn_timeout_duration client connection timeout. 0 for no timeout.
   *                              default no timeout.
   * @param is_enable_tcp_no_delay is tcp socket allow
   */
  coro_rpc_server_base(size_t thread_num = std::thread::hardware_concurrency(),
                       unsigned short port = 9001,
                       std::string address = "0.0.0.0",
                       std::chrono::steady_clock::duration
                           conn_timeout_duration = std::chrono::seconds(0),
                       bool is_enable_tcp_no_delay = true)
      : pool_(thread_num),
        flag_{stat::init},
        is_enable_tcp_no_delay_(is_enable_tcp_no_delay),
        conn_timeout_duration_(conn_timeout_duration) {
    init_acceptors(address, port);
  }

  coro_rpc_server_base(size_t thread_num, std::string address,
                       std::chrono::steady_clock::duration
                           conn_timeout_duration = std::chrono::seconds(0),
                       bool is_enable_tcp_no_delay = true)
      : pool_(thread_num),
        flag_{stat::init},
        is_enable_tcp_no_delay_(is_enable_tcp_no_delay),
        conn_timeout_duration_(conn_timeout_duration) {
    init_acceptors(address, 0);
  }

  coro_rpc_server_base(
      const server_config& config,
      std::vector<std::unique_ptr<coro_io::server_acceptor_base>> acceptors =
          {})
      : pool_(config.thread_num),
        flag_{stat::init},
        is_enable_tcp_no_delay_(config.is_enable_tcp_no_delay),
        conn_timeout_duration_(config.conn_timeout_duration) {
#ifdef YLT_ENABLE_SSL
    if (config.ssl_config) {
      use_ssl_ = init_ssl_context_helper(context_, config.ssl_config.value());
    }
#ifdef YLT_ENABLE_NTLS
    else if (config.ssl_ntls_config) {
      use_ssl_ =
          init_ntls_context_helper(context_, config.ssl_ntls_config.value());
    }
#endif  // YLT_ENABLE_NTLS
#endif
#ifdef YLT_ENABLE_IBV
    if (!config.ibv_config.has_value() && !config.ibv_dev_lists.empty()) {
      ibv_config_ = coro_io::ib_socket_t::config_t{};
    }
    if (config.ibv_config) {
      init_ibv(config.ibv_config.value(), std::move(config.ibv_dev_lists));
    }
#endif
    if (!acceptors.empty()) {
      acceptors_ = std::move(acceptors);
    }
    else {
      init_acceptors(config.address, config.port);
    }
#ifdef YLT_ENABLE_URMA
    if (config.urma_config) {
      init_urma(config.urma_config.value());
    }
#endif
#ifdef YLT_ENABLE_ND
    if constexpr (requires {
                    config.nd_config;
                    config.nd_port;
                    config.nd_address;
                  }) {
      if (config.nd_config) {
        init_nd(config.nd_config.value(), config.nd_port, config.nd_address);
      }
    }
#endif
  }

  ~coro_rpc_server_base() {
    ELOG_INFO << "coro_rpc_server will quit";
    stop();
  }

#ifdef YLT_ENABLE_SSL
  void init_ssl(const ssl_configure& conf) {
    use_ssl_ = init_ssl_context_helper(context_, conf);
  }
#ifdef YLT_ENABLE_NTLS
  void init_ntls(const ssl_ntls_configure& conf) {
    use_ssl_ = init_ntls_context_helper(context_, conf);
  }
#endif  // YLT_ENABLE_NTLS
#endif
#ifdef YLT_ENABLE_IBV
  void init_ibv(
      const coro_io::ib_socket_t::config_t& conf = {},
      std::vector<std::shared_ptr<coro_io::ib_device_t>> ibv_dev_lists = {}) {
    ibv_config_ = conf;
    ibv_dev_lists_ = std::move(ibv_dev_lists);
  }
#endif
#ifdef YLT_ENABLE_URMA
  void init_urma(const coro_io::urma_socket_t::config_t& conf = {}) {
    urma_config_ = conf;
  }

  void init_urma_from_env_if_default() {
    if (urma_config_.has_value())
      return;
#ifdef YLT_ENABLE_IBV
    if (ibv_config_.has_value())
      return;
#endif
#ifdef YLT_ENABLE_SSL
    if (use_ssl_)
      return;
#endif
    if (auto urma_config = coro_io::try_make_urma_rpc_config()) {
      urma_config_ = *urma_config;
    }
  }
#endif
#ifdef YLT_ENABLE_ND
  void init_nd(const coro_io::nd_socket_t::config_t& conf = {},
               uint16_t nd_port = 0, std::string nd_address = {}) {
    coro_io::server_acceptor_base* fallback_acceptor = nullptr;
    std::string fallback_address;
    if (!acceptors_.empty()) {
      fallback_acceptor = acceptors_.front().get();
      fallback_address = std::string(acceptors_.front()->address());
    }
    if (nd_address.empty()) {
      nd_address = std::move(fallback_address);
    }
    acceptors_.push_back(std::make_unique<nd_server_acceptor>(
        nd_address, nd_port, conf, fallback_acceptor));
  }
#endif

  /*!
   * Start the server in blocking mode
   *
   * If the port is used, it will return a non-empty error code.
   *
   * @return error code if start failed, otherwise block until server stop.
   */
  [[nodiscard]] coro_rpc::err_code start() noexcept {
    return async_start().get();
  }

 private:
  async_simple::Future<coro_rpc::err_code> make_error_future(
      coro_rpc::err_code&& err) {
    async_simple::Promise<coro_rpc::err_code> p;
    p.setValue(std::move(err));
    return p.getFuture();
  }

 public:
  const std::vector<std::unique_ptr<coro_io::server_acceptor_base>>&
  get_acceptors() const noexcept {
    return acceptors_;
  }

  std::size_t connection_count() const noexcept {
    std::unique_lock lock(conns_mtx_);
    return conns_.size();
  }
  async_simple::Future<coro_rpc::err_code> async_start() noexcept {
    {
      std::unique_lock lock(start_mtx_);
      if (flag_ != stat::init) {
        if (flag_ == stat::started) {
          ELOG_INFO << "start again";
        }
        else if (flag_ == stat::stop) {
          ELOG_INFO << "has stoped";
        }
        return make_error_future(
            coro_rpc::err_code{coro_rpc::errc::server_has_ran});
      }
#ifdef YLT_ENABLE_URMA
      init_urma_from_env_if_default();
#endif
      for (size_t i = 0; i < acceptors_.size(); ++i) {
        auto& acceptor = acceptors_[i];
        acceptor->set_io_threads_pool(&pool_);
        auto ec = acceptor->listen();
        if (ec != coro_io::listen_errc::ok) {
          errc_ = map_listen_error(ec);
          for (auto& opened : acceptors_) {
            opened->close_now();
          }
          break;
        }
#if defined(__linux__)
        bool needs_ipv4_acceptor = acceptor->ipv6_dual_stack() &&
                                   acceptor->port() > 0 &&
                                   acceptors_.size() == 1;
        auto acceptor_port = acceptor->port();
        if (needs_ipv4_acceptor) {
          add_acceptor("0.0.0.0", acceptor_port);
          acceptors_.back()->set_io_threads_pool(&pool_);
          ELOG_INFO << "Dual-stack: added IPv4 acceptor on 0.0.0.0:"
                    << acceptor_port;
        }
#endif
      }
      if (!errc_) {
        if constexpr (requires(typename server_config::executor_pool_t& pool) {
                        pool.run();
                      }) {
          thd_ = std::thread([this] {
            pool_.run();
          });
        }
        flag_ = stat::started;
      }
      else {
        flag_ = stat::stop;
      }
    }
    if (!errc_) {
      async_simple::Promise<coro_rpc::err_code> promise;
      auto future = promise.getFuture();
      accept().start([this, p = std::move(promise)](
                         async_simple::Try<coro_rpc::err_code>&& res) mutable {
        ELOG_INFO << "server quit!";
        if (res.hasError()) {
          try {
            std::rethrow_exception(res.getException());
          } catch (const std::exception& e) {
            ELOG_ERROR << "server quit with exception: " << e.what();
          }
          stop();
          errc_ = coro_rpc::err_code{coro_rpc::errc::io_error};
          p.setValue(errc_);
        }
        else {
          auto& value = res.value();
          if (value.ec == coro_rpc::errc::operation_canceled) {
            ELOG_INFO << "server quit: " << value.message();
          }
          else {
            ELOG_ERROR << "server quit with error: " << value.message();
          }
          p.setValue(value);
        }
      });
      return future;
    }
    else {
      return make_error_future(coro_rpc::err_code{errc_});
    }
  }

  /*!
   * Stop server
   *
   * Block and wait server stops.
   */
  void stop() {
    std::unique_lock lock(start_mtx_);
    if (flag_ == stat::stop) {
      return;
    }

    ELOG_INFO << "begin to stop coro_rpc_server";

    if (flag_ == stat::started) {
      for (auto& acceptor : acceptors_) acceptor->close();
      {
        std::unique_lock lock(conns_mtx_);
        ELOG_INFO << "total connection count: " << conns_.size();
        for (auto& conn_weak : conns_) {
          auto conn = conn_weak.second.lock();
          if (conn && !conn->has_closed()) {
            conn->async_close();
          }
        }

        conns_.clear();
      }

      if (subserver_stop_) {
        subserver_stop_();
      }
      ELOG_INFO << "wait for server's thread-pool finish all work.";
      pool_.stop();
      ELOG_INFO << "server's thread-pool finished.";
    }
    if (thd_.joinable()) {
      thd_.join();
    }

    ELOG_INFO << "stop coro_rpc_server ok.";
    flag_ = stat::stop;
  }

  /*!
   * Get listening port
   * @return listening port
   */
  uint16_t port() const { return acceptors_[0]->port(); };
  /*
   * Get listening address
   * @return listening address
   */
  std::string_view address() const { return acceptors_[0]->address(); }
  coro_rpc::err_code get_errc() const { return errc_; }

  template <typename... ServerType>
  void add_subserver(
      std::function<void(coro_io::socket_wrapper_t&& socket,
                         std::string_view magic_number, ServerType&... server)>
          dispatcher,
      std::unique_ptr<ServerType>... server) {
    auto servers = std::make_shared<std::tuple<std::unique_ptr<ServerType>...>>(
        std::move(server)...);
    subserver_stop_ = [servers] {
      auto stop_one = [](auto& ptr) {
        if constexpr (requires { ptr->stop(); }) {
          ptr->stop();
        }
      };
      std::apply(
          [&](auto&... ptr) {
            (stop_one(ptr), ...);
          },
          *servers);
    };
    connection_transfer_ = [dispatcher = std::move(dispatcher), servers](
                               coro_io::socket_wrapper_t&& socket,
                               std::string_view magic_number,
                               int index = -1) mutable {
      std::apply(
          [&dispatcher, &socket, magic_number](auto&... server) {
            dispatcher(std::move(socket), magic_number, *server...);
          },
          *servers);
    };
  }

  /*!
   * Register RPC service functions (member function)
   *
   * Before RPC server started, all RPC service functions must be registered.
   * All you need to do is fill in the template parameters with the address of
   * your own RPC functions. If RPC function is registered twice, the program
   * will be terminate with exit code `EXIT_FAILURE`.
   *
   * Note: All functions must be member functions of the same class.
   *
   * ```cpp
   * class test_class {
   *  public:
   *  void plus_one(int val) {}
   *  std::string get_str(std::string str) { return str; }
   * };
   * int main() {
   *   test_class obj{};
   *   // register member functions
   *   register_handler<&test_class::plus_one, &test_class::get_str>(&obj);
   *   return 0;
   * }
   * ```
   *
   * @tparam first the address of RPC function. e.g. `&foo::bar`
   * @tparam func the address of RPC function. e.g. `&foo::bar`
   * @param self the object pointer corresponding to these member functions
   */

  template <auto first, auto... functions>
  void register_handler(util::class_type_t<decltype(first)>* self) {
    router_.template register_handler<first, functions...>(self);
  }

  template <auto first>
  void register_handler(util::class_type_t<decltype(first)>* self,
                        const auto& key) {
    router_.template register_handler<first>(self, key);
  }

  /*!
   * Register RPC service functions (non-member function)
   *
   * Before RPC server started, all RPC service functions must be registered.
   * All you need to do is fill in the template parameters with the address of
   * your own RPC functions. If RPC function is registered twice, the program
   * will be terminate with exit code `EXIT_FAILURE`.
   *
   * ```cpp
   * // RPC functions (non-member function)
   * void hello() {}
   * std::string get_str() { return ""; }
   * int add(int a, int b) {return a + b; }
   * int main() {
   *   register_handler<hello>();         // register one RPC function at once
   *   register_handler<get_str, add>();  // register multiple RPC functions at
   * once return 0;
   * }
   * ```
   *
   * @tparam first the address of RPC function. e.g. `foo`, `bar`
   * @tparam func the address of RPC function. e.g. `foo`, `bar`
   */

  template <auto... functions>
  void register_handler() {
    router_.template register_handler<functions...>();
  }

  template <auto func>
  void register_handler(const auto& key) {
    router_.template register_handler<func>(key);
  }

  auto& get_io_context_pool() noexcept { return pool_; }

  /*!
   * Set client filter callback
   * @param filter callback function that takes endpoint and returns bool
   *               true to allow connection, false to reject
   */
  void client_filter(
      std::function<bool(const asio::ip::tcp::endpoint&)> filter) {
    client_filter_ = std::move(filter);
  }

  /*!
   * Set connection admission callbacks, so a server can bound the number of
   * connections it holds. Both run on the server's IO threads and must be
   * thread-safe; set them before starting the server.
   *
   * @param admit called for every accepted socket, before the connection
   *              object is created. Return false to close the socket right
   *              away. Runs on the acceptor's IO thread.
   * @param closed called exactly once for every socket that `admit` let
   *               through, when that connection is closed. It is not called
   *               for rejected sockets, so `admit` should only account for
   *               connections it accepted.
   */
  void connection_admission(std::function<bool()> admit,
                            std::function<void()> closed) {
    connection_admit_ = std::move(admit);
    connection_closed_ = std::move(closed);
  }

 private:
  async_simple::coro::Lazy<coro_rpc::err_code> accept() {
    std::vector<async_simple::coro::Lazy<coro_rpc::err_code>> tasks;
    if (acceptors_.empty()) {
      ELOG_ERROR << "no acceptor to accept, you need init server by at least "
                    "one acceptor to start server";
      co_return coro_rpc::err_code{coro_rpc::errc::io_error};
    }
    for (auto& acceptor : acceptors_) {
      tasks.emplace_back(accept_impl(*acceptor));
    }
    auto results = co_await async_simple::coro::collectAny(std::move(tasks));
    ELOG_INFO << "acceptor:" << acceptors_[results.index()]->address() << ":"
              << acceptors_[results.index()]->port()
              << " exit by:" << results.value();
    co_return results.value();
  }

  uint64_t get_global_conn_id() {
    static std::atomic<uint64_t> global_conn_id = 0;
    return ++global_conn_id;
  }
  async_simple::coro::Lazy<coro_rpc::err_code> accept_impl(
      coro_io::server_acceptor_base& acceptor) {
    ELOG_INFO << "begin to accept looping";
    for (;;) {
      auto result = co_await acceptor.accept();
      std::error_code error;
#ifdef UNIT_TEST_INJECT
      if (result.has_value()) {
        if (g_action == inject_action::force_inject_server_accept_error) {
          coro_io::socket_wrapper_t& wrapper = result.value();
          asio::error_code ignored_ec;
          wrapper.close();
          g_action = inject_action::nothing;
          result = ylt::unexpected<std::error_code>{
              make_error_code(std::errc::io_error)};
          // only inject once
        }
      }
#endif
      if (!result.has_value()) {
        auto error = result.error();
        if (error == asio::error::operation_aborted ||
            error == asio::error::bad_descriptor) {
          ELOG_DEBUG << "server accept stopped: " << error.message();
          co_return coro_rpc::errc::operation_canceled;
        }
        else {
          ELOG_ERROR << "server accept failed:" << error.message();
        }
        continue;
      }
      coro_io::socket_wrapper_t& wrapper = result.value();

      // Client filter check
      if (client_filter_) {
        asio::ip::tcp::endpoint remote_endpoint = {
            wrapper.remote_endpoint().address,
            (uint16_t)wrapper.remote_endpoint().port};

        if (!client_filter_(remote_endpoint)) {
          ELOG_WARN << "Connection from "
                    << remote_endpoint.address().to_string()
                    << " rejected by client filter";
          continue;
        }
        ELOG_INFO << "Connection from " << remote_endpoint.address().to_string()
                  << " allowed by client filter";
      }

      // Admission check, before any per-connection resource is allocated
      if (connection_admit_ && !connection_admit_()) {
        ELOG_WARN << "connection rejected by admission control";
        wrapper.close();
        continue;
      }

      uint64_t conn_id = get_global_conn_id();
      ELOG_INFO << "new client conn_id " << conn_id << " coming, peer addr["
                << wrapper.remote_endpoint() << "], local addr["
                << wrapper.local_endpoint() << "]";

      if (auto& socket = wrapper.socket(); socket) {
        if (is_enable_tcp_no_delay_) {
          std::error_code error;
          socket->set_option(asio::ip::tcp::no_delay(true), error);
        }
#ifdef YLT_ENABLE_SSL
        if (use_ssl_) {
          wrapper = coro_io::socket_wrapper_t{std::move(*socket),
                                              wrapper.get_executor(), context_};
        }
#endif
      }
      auto conn = std::make_shared<coro_connection>(std::move(wrapper),
                                                    conn_timeout_duration_);
      conn->set_quit_callback(
          [this](const uint64_t& id) {
            {
              std::unique_lock lock(conns_mtx_);
              conns_.erase(id);
            }
            // Outside the lock: the callback is user code and may touch
            // state that locks conns_mtx_ again. Call the registered object
            // itself, not a copy, so state kept inside it accumulates.
            if (connection_closed_) {
              connection_closed_();
            }
          },
          conn_id);
      {
        std::unique_lock lock(conns_mtx_);
        conns_.emplace(conn_id, conn);
      }
      ELOG_TRACE << "start new connection, conn_id:" << conn_id;
      start_one(std::move(conn))
          .directlyStart(
              [id = conn_id, this](async_simple::Try<void>&& res) {
                ELOG_INFO << "connection over, conn id:" << id;
              },
              wrapper.get_executor());
    }
    co_return coro_rpc::err_code{};
  }

#ifdef YLT_ENABLE_IBV

  std::shared_ptr<coro_io::ib_device_t> get_rr_device() {
    assert(ibv_dev_lists_.size());
    return ibv_dev_lists_[rr_index_.fetch_add(1, std::memory_order_relaxed) %
                          ibv_dev_lists_.size()];
  }

  async_simple::coro::Lazy<bool> update_to_rdma(coro_connection* conn) {
    bool init_ok = true;
    auto& wrapper = conn->socket_wrapper();
    try {
      if (!ibv_dev_lists_.empty()) {
        ibv_config_->device = get_rr_device();
      }
      wrapper = {std::move(*wrapper.socket()), wrapper.get_executor(),
                 *ibv_config_};
    } catch (...) {
      ELOG_WARN << "init rdma connection failed";
      init_ok = false;
    }
    co_return init_ok;
  }
#endif
#ifdef YLT_ENABLE_URMA
  async_simple::coro::Lazy<bool> update_to_urma(coro_connection* conn) {
    bool init_ok = true;
    auto& wrapper = conn->socket_wrapper();
    ELOG_DEBUG << "URMA update_to_urma: conn_id=" << conn->get_connection_id()
               << " remote=" << conn->get_remote_endpoint();
    try {
      wrapper = {std::move(*wrapper.socket()), wrapper.get_executor(),
                 urma_config_.value_or(coro_io::urma_socket_t::config_t{})};
      ELOG_INFO << "URMA socket created for conn_id="
                << conn->get_connection_id();
    } catch (...) {
      ELOG_WARN << "URMA init urma connection failed, conn_id="
                << conn->get_connection_id();
      init_ok = false;
    }
    co_return init_ok;
  }
#endif

  async_simple::coro::Lazy<void> start_one(
      std::shared_ptr<coro_connection> conn) noexcept {
    [[maybe_unused]] bool init_failed = false;

    ELOG_TRACE << "start handshake for conn:" << conn->get_connection_id()
               << ",local endpoint:" << conn->get_local_endpoint()
               << ",remote endpoint:" << conn->get_remote_endpoint();
    auto result =
        co_await conn->handshake<typename server_config::rpc_protocol>();
    if (result.ec.value() &&
        result.ec.value() != (int)std::errc::protocol_error) {
      ELOG_WARN << "connection error:" << result.ec.message();
      co_return;
    }
    ELOG_TRACE << "finish handshake for conn:" << conn->get_connection_id();
    if (result.ec == std::errc::protocol_error) {
      do {
#ifdef YLT_ENABLE_IBV
        if (ibv_config_.has_value() && result.magic_number.size() == 1 &&
            result.magic_number[0] ==
                coro_io::ib_socket_t::ib_md5_first_header) {
          ELOG_TRACE << "protocol is rdma, try to update";
          auto result = co_await update_to_rdma(conn.get());
          if (!result) {
            ELOG_WARN << "rdma init failed";
            co_return;
          }
          break;
        }
#endif
#ifdef YLT_ENABLE_URMA
        if (urma_config_.has_value() && result.magic_number.size() == 1 &&
            result.magic_number[0] ==
                coro_io::urma_socket_t::urma_md5_first_header) {
          ELOG_TRACE << "protocol is urma, try to update";
          auto result = co_await update_to_urma(conn.get());
          if (!result) {
            ELOG_WARN << "urma init failed";
            co_return;
          }
          break;
        }
#endif
        if (connection_transfer_) {
          ELOG_TRACE
              << "protocol is not coro_rpc. try to transfer to other server";
          connection_transfer_(std::move(conn->socket_wrapper()),
                               result.magic_number);
        }
        co_return;
      } while (false);
    }
    co_await conn->template start<typename server_config::rpc_protocol>(
        router_, result.magic_number);
  }

  typename server_config::executor_pool_t pool_;

  std::thread thd_;
  stat flag_;

  std::mutex start_mtx_;
  std::unordered_map<uint64_t, std::weak_ptr<coro_connection>> conns_;
  mutable std::mutex conns_mtx_;

  typename server_config::rpc_protocol::router router_;

  std::vector<std::unique_ptr<coro_io::server_acceptor_base>> acceptors_;
  bool is_enable_tcp_no_delay_;
  coro_rpc::err_code errc_ = {};
  std::chrono::steady_clock::duration conn_timeout_duration_;

  async_simple::util::move_only_function<void(coro_io::socket_wrapper_t&& soc,
                                              std::string_view magic_number)>
      connection_transfer_;
  std::function<void()> subserver_stop_;

#ifdef YLT_ENABLE_SSL
  asio::ssl::context context_{asio::ssl::context::sslv23};
  bool use_ssl_ = false;
#endif
#ifdef YLT_ENABLE_IBV
  std::optional<coro_io::ib_socket_t::config_t> ibv_config_;
  std::vector<std::shared_ptr<coro_io::ib_device_t>> ibv_dev_lists_;
  std::atomic<std::size_t> rr_index_ = 0;
#endif
#ifdef YLT_ENABLE_URMA
  std::optional<coro_io::urma_socket_t::config_t> urma_config_;
#endif

  std::function<bool(const asio::ip::tcp::endpoint&)> client_filter_;
  std::function<bool()> connection_admit_;
  std::function<void()> connection_closed_;
};
}  // namespace coro_rpc
