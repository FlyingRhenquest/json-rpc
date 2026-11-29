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
#include <fr/json-rpc/Error.h>
#include <fr/json-rpc/Server.h>
#include <rfl.hpp>
#include <rfl/json.hpp>
#include <stdexec/execution.hpp>

#include <functional>
#include <future>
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
   * An async transport for a server.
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
      _outChannel(_ctx, nMsgBuffer)
    {
      auto pin = stdexec::starts_on(_pool.get_scheduler(), processIn());
      auto pout = stdexec::starts_on(_pool.get_scheduler(), processOut());

      _scope.spawn(pin);
      _scope.spawn(pout);
      _ioThread = std::jthread([this](std::stop_token) {
        _ctx.run();
      });
    }

    ~ServerAsync() {
        shutdown();
    }

    void join() {
      if (_ioThread.joinable()) {
        _ioThread.join();
      }
    }

    void shutdown() {
    if (_shutDown.exchange(true)) {
        return;
      }

      // Post pipe teardown onto _ctx so only _ioThread touches _in, _out, and io_uring
      boost::asio::post(_ctx, [this]() {
        _scope.request_stop();
        _outChannel.close();
        boost::system::error_code ignored;
        _in.cancel(ignored);
        _out.cancel(ignored);
        _in.close(ignored);
        _out.close(ignored);
      });

      stdexec::sync_wait(_scope.on_empty());

      if (_ioThread.joinable()) {
        _ioThread.join();
      }
    }

  private:
    ServerType& _server;
    boost::asio::io_context &_ctx;
    ReadStreamType& _in;
    WriteStreamType& _out;
    exec::static_thread_pool _pool;
    std::jthread _ioThread;
    Channel _outChannel;
    exec::async_scope _scope;
    std::atomic<bool> _closed{false};
    std::atomic<bool> _shutDown = false;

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
          // This wakes up processOut so it can shut down
          _outChannel.close();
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

  /**
   * Null client transport -- does nothing
   */
  class NullClientTransport {
  public:
    using IdType = std::optional<rfl::Generic>;
    void join() {}
    void shutdown() {}

    std::future<std::string> send(std::string& request) {
      std::promise<std::string> ret;
      auto future = ret.get_future();
      ret.set_value("");
      return future;
    }
    void cancel(IdType id) {}
  };

  /**
   * An async transport for the client. This works a bit differently than the server one;
   * you can use it for multiple clients and it'll keep track of IDs and route messages to
   * the client that sent the request. Notifications not implemented yet.
   */

  template <typename ReadStreamType, typename WriteStreamType>
  class ClientAsync {
  public:
    using Channel = boost::asio::experimental::channel<void(boost::system::error_code, std::string)>;
    using MessageKey = std::variant<std::string, int, std::monostate>;
    using IdType = std::optional<rfl::Generic>;

    ClientAsync(boost::asio::io_context &ctx,
                ReadStreamType& in,
                WriteStreamType& out,
                uint32_t nThreads = 4,
                std::size_t nMsgBuffer = 16ul) :
      _ctx(ctx),
      _in(in),
      _out(out),
      _pool{nThreads},
      _outChannel{_ctx, nMsgBuffer}
    {
      auto pin = stdexec::starts_on(_pool.get_scheduler(), processIn());
      auto pout = stdexec::starts_on(_pool.get_scheduler(), processOut());
      _scope.spawn(pin);
      _scope.spawn(pout);
      _ioThread = std::jthread([this](std::stop_token) {
        _ctx.run();
      });
    }

    ~ClientAsync() {
      if (!_shutDown.load()) {
        shutdown();
      }
    }

    void join() {
      if (!_ioThread.joinable()) {
        _ioThread.join();
      }
    }

    void shutdown() {
      if (_shutDown.exchange(true)) {
        return;
      }

      // Post pipe teardown onto _ctx so only _ioThread touches _in, _out, and io_uring
      boost::asio::post(_ctx, [this]() {
        _scope.request_stop();
        _outChannel.close();
        boost::system::error_code ignored;
        _in.cancel(ignored);
        _out.cancel(ignored);
        _in.close(ignored);
        _out.close(ignored);
      });

      stdexec::sync_wait(_scope.on_empty());

      if (_ioThread.joinable()) {
        _ioThread.join();
      }
    }

    /**
     * send sends a request and returns a promise you can cash in to get your
     * string.
     */
    std::future<std::string> send(std::string& request) {
      std::promise<std::string> alternateReturn; // For errors and empty requests
      auto ret = alternateReturn.get_future();
      bool sendRequest = true;
      IdType id = getId(request);
      // TODO: Make sure server doesn't reply to requests with empty IDs
      if (id.has_value()) {
        auto key = rfl::from_generic<MessageKey>(id.value());
        if (!key) {
          throw std::runtime_error("Key conversion error");
        }
        std::lock_guard lock(_pendingMutex);
        auto [it, inserted] = _pendingRequests.emplace(*key, std::promise<std::string>{});
        if (!inserted) {
          Response<^^errorFn> error;
          error.id = id;
          error.error = Error{ERRORS::INVALID_REQUEST, "Duplicated JSON-RPC request ID"};
          auto responseText = rfl::json::write(error);
          alternateReturn.set_value(std::move(responseText));
          sendRequest = false;
        } else {
          // Replace alternate return future with the response one
          ret = it->second.get_future();
        }
      } else {
        alternateReturn.set_value("");
      }
      if (sendRequest) {
        auto queue = stdexec::starts_on(_pool.get_scheduler(), queueRequest(request));
        _scope.spawn(queue);
      }
      return ret;
    }

    /**
     * Cancel ID so client can time out
     */
    void cancel(IdType id) {
      if (id.has_value()) {
        std::lock_guard<std::mutex> lock(_pendingMutex);
        auto key = rfl::from_generic<MessageKey>(id.value());
        if (!key) {
          return;
        }
        auto it = _pendingRequests.find(*key);
        if (it == _pendingRequests.end()) {
          return;
        }
        _pendingRequests.erase(it);
      }
    }

  private:
    boost::asio::io_context& _ctx;
    ReadStreamType& _in;
    WriteStreamType& _out;
    exec::static_thread_pool _pool;
    Channel _outChannel;
    std::jthread _ioThread;
    exec::async_scope _scope;
    std::atomic<bool> _closed{false};
    std::atomic<bool> _running{false};
    std::mutex _pendingMutex;
    std::unordered_map<MessageKey, std::promise<std::string>> _pendingRequests;
    std::atomic<bool> _shutDown = false;

    struct Id {
      IdType id;
    };

    /**
     * Retrieves ID in requests and responses
     */
    IdType getId(std::string& json) {
      IdType id;
      auto i = rfl::json::read<Id>(json);
      if (i.has_value()) {
        id = i->id;
      }
      return id;
    }

    /**
     * Error function for creating error responses. Does nothing.
     */
    void errorFn() {}

    /**
     * Pipeline to queue request to output channel to eventually be sent
     * by the outbound processor.
     */
    auto queueRequest(std::string& request) {
      return stdexec::just(std::move(request))
        | stdexec::let_value([this](std::string &line) mutable {
          // Write string to outbound channel
          // Channel processor will pick them up and write them
          // to the stream whenever.
          return _outChannel.async_send(boost::system::error_code{}, std::move(line), exec::asio::use_sender);
        });
    }

    /**
     * Outbound channel processor reads from channel and writes to server.
     */
    auto processOut() {
      return stdexec::just()
        | stdexec::let_value([this]() {
          return _outChannel.async_receive(exec::asio::use_sender);
        })
        | stdexec::let_value([this](std::string& msg) {
          msg.push_back('\n');
          return boost::asio::async_write(_out, boost::asio::buffer(msg))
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

    /**
     * Inbound processor -- receive messages and route to the correct
     * promise if necessary.
     */
    auto processIn() {
      auto buffer = std::make_shared<std::string>();

      return stdexec::just()
        | stdexec::let_value([this, buffer]() {
          return boost::asio::async_read_until(_in, boost::asio::dynamic_buffer(*buffer), '\n');
        })
        | stdexec::then([this, buffer](std::size_t nBytes) {
          std::size_t len = nBytes > 0 ? nBytes - 1 : 0;
          std::string line = buffer->substr(0, len);
          buffer->erase(0, nBytes);

          if (!line.empty()) {
            auto route = stdexec::starts_on(_pool.get_scheduler(), routeLine(line));
            _scope.spawn(route);
          }
          return _closed.load();
        })
        | stdexec::upon_error([this](auto&&) {
          _closed = true;
          _outChannel.close();
          return _closed.load();
        })
        | exec::repeat_until();
    }

    /**
     * Handles actually routing a line to a promise
     */
    auto routeLine(std::string& line) {
      return stdexec::just(std::move(line))
        | stdexec::then([this](std::string line) {
          std::promise<std::string> promise;
          IdType id = getId(line);
          if (id.has_value()) {
            std::lock_guard<std::mutex> lock(_pendingMutex);
            // Look up ID in our pending requests
            auto key = rfl::from_generic<MessageKey>(id.value());
            if (!key) {
              return;
            }
            auto it = _pendingRequests.find(*key);
            if (it == _pendingRequests.end()) {
              // Unknown ID or the ID timed out and was cancelled
              return;
            }
            promise = std::move(it->second);
            _pendingRequests.erase(it);
          } else {
            // TODO: Implement logic
            // No ID, may be notify, may be error. If it's an error, we
            // can't route it at this point. If it's a notify, we can
            // notify all clients.
          }
          promise.set_value(std::move(line));
        });
    }

  };

}
