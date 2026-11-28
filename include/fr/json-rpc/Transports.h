/**
 * Copyright 2026 Bruce Ide
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.

 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.

 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <boost/asio.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <condition_variable>
#include <exec/asio/asio_config.hpp>
#include <exec/asio/use_sender.hpp>
#include <exec/async_scope.hpp>
#include <exec/repeat_until.hpp>
#include <exec/static_thread_pool.hpp>
#include <fr/json-rpc/Client.h>
#include <fr/json-rpc/Server.h>
#include <rfl.hpp>
#include <rfl/json.hpp>
#include <stdexec/execution.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <variant>

namespace fr::json_rpc::transports {

  /**
   * An Async transport for a server.
   */

  template <typename ServerType, typename ReadStreamType, typename WriteStreamType>
  requires RpcServer<ServerType>
  class ServerAsync {
  public:
    using Channel = boost::asio::experimental::channel<void(boost::system::error_code, std::string)>;

    ServerAsync(ServerType& server,
                boost::asio::io_context &ctx,
                ReadStreamType& in,
                WriteStreamType& out,
                uint32_t nThreads = 4,
                std::size_t nMsgBuffer = 16ul) :
      _server(server),
      _ctx(ctx),
      _in(in),
      _out(out),
      _pool{nThreads},
      _outChannel(_ctx)
    {
      auto pin = stdexec::starts_on(_pool.get_scheduler(), processIn());
      auto pout = stdexec::starts_on(_pool.get_scheduler(), processOut());

      _scope.spawn(pin);
      _scope.spawn(pout);
      _ioThread = std::jthread([this](std::stop_token) {
        _ctx.run();
      });
    }

    void join() {
      if (_ioThread.joinable()) {
        _ioThread.join();
      }
    }

    ~ServerAsync() {
    }

    void shutdown() {
      _outChannel.close();
      boost::system::error_code ignored;
      _in.close(ignored);
      _out.close(ignored);
      stdexec::sync_wait(_scope.on_empty());
      if (_ioThread.joinable()) {
        _ioThread.join();
      }
      _ctx.stop();
    }

  private:
    boost::asio::io_context &_ctx;
    ServerType& _server;
    ReadStreamType& _in;
    WriteStreamType& _out;
    exec::static_thread_pool _pool;
    std::jthread _ioThread;
    Channel _outChannel;
    exec::async_scope _scope;
    std::atomic<bool> _closed{false};

    /**
     * processIn returns a stdexec pipeline that processes the inbound
     * stream and kicks off server requests with any strings that come in.
     * This runs until we get an IO error from the pipe (EOF or whatever).
     * This gets started in the constructor.
     */

    auto processIn() {
      auto buffer = std::make_shared<std::string>();

      return stdexec::just()
        | stdexec::let_value([this, buffer]() {
          return boost::asio::async_read_until(_in, boost::asio::dynamic_buffer(*buffer), '\n');
        })
        | stdexec::then([this, buffer](std::size_t nBytes) {
          // Elide the \n (Though it wouldn't bother our serialization)
          std::size_t len = nBytes > 0 ? nBytes - 1 : 0;
          std::string line = buffer->substr(0,len);
          buffer->erase(0, nBytes);

          if (!line.empty()) {
            auto handler =
              stdexec::starts_on(_pool.get_scheduler(), stdexec::just(std::move(line))
                                 | stdexec::let_value([this](std::string& line) mutable {
                                   auto response = _server.request(line);
                                   return _outChannel.async_send(boost::system::error_code{}, std::move(response),
                                                                 exec::asio::use_sender);
                                 }));
            // Start request in the threadpool
            _scope.spawn(handler);
            return _closed.load();
          }
          return _closed.load();
        })
        | stdexec::upon_error([this](auto&&) {
          _closed = true;
          return _closed.load();
        })
        | exec::repeat_until(); // Repeat until something in this pipeline returns true
    }

    /**
     * processOut returns a stdexec pipeline that writes bytes from the outbound
     * channel to the outbound stream. This is started in the constructor.
     */
    auto processOut() {
      return stdexec::just()
        | stdexec::let_value([this]() {
          return _outChannel.async_receive(exec::asio::use_sender);
        })
        | stdexec::let_value([this](std::string& msg) {
          msg.push_back('\n');
          return boost::asio::async_write(_out, boost::asio::buffer(msg))
            // Final then preserves msg until after asio is done writing it
            | stdexec::then([msg](std::size_t) {
              return false;
            });
        })
        | stdexec::upon_error([this](auto&&) {
          _closed = true;
          return _closed.load();
        })
        | exec::repeat_until();
    }
  };



}
