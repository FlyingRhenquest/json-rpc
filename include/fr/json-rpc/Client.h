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
#include <chrono>
#include <concepts>
#include <fr/json-rpc/Error.h>
#include <fr/json-rpc/Function.h>
#include <fr/json-rpc/Request.h>
#include <fr/json-rpc/Response.h>
#include <fr/json-rpc/Transports.h>
#include <memory>
#include <rfl.hpp>
#include <rfl/json.hpp>
#include <stdexcept>
#include <utility>

namespace fr::json_rpc {

  template <typename T, typename... Args>
  concept RpcClient = requires(T client, typename T::IdType id, Args&&... args, std::string response) {
    typename T::IdType;
    { client.encode(id, std::forward<Args>(args)...) } -> std::same_as<std::string>;
    { client.decode(response) };
  };

  /**
   * Our client. This takes a reflection of one function and encodes
   * a request to that function. It will also decode the response from
   * the server, if it receives one.
   *
   * @tparam Freflect - Function refleciton -- a std::meta::info for a function
   * @tparam Transport type - Set to a transport if you want to use one
   */

  template <std::meta::info Freflect, typename TransportType = transports::NullClientTransport>
  struct Client {
  public:

    using IdType = std::optional<rfl::Generic>;
    using ReturnType = [: std::meta::return_type_of(Freflect) :];

    /**
     * Encode a request
     *
     * @param id - A string or int. Use std::nullopt if you don't want one. Use
     *             std::monostate if you want it to encode as "null".
     * @param args... - Arguments for the function you want to call
     */
    template <typename... Args>
    std::string encode(IdType id, Args&&... args) {
      std::string ret;
      Request<Freflect> request(id, args...);
      ret = rfl::json::write(request);
      return ret;
    }

    /**
     * Decode a response. This will throw an Error if the response
     * contains an Error. You can query the ID of this call with
     * lastId(), until the next decode call.
     *
     */
    Response<Freflect> decode(std::string response) {
      auto r = rfl::json::read<Response<Freflect>>(response);
      if (!r) {
        throw std::runtime_error("No response received");
      }
      return *r;
    }

    void setTransport(std::shared_ptr<TransportType> transport) {
      _transport = transport;
    }

    void setTimeout(std::chrono::milliseconds ms) {
      _timeout = ms;
    }

    template <typename... Args>
    ReturnType operator()(IdType id, Args&&... args) {
      Response<Freflect> ret;
      std::string request = this->encode(id, std::forward<Args>(args)...);
      auto pending = _transport->send(request);
      std::string response;
      if (pending.wait_for(_timeout) == std::future_status::ready) {
        response = pending.get();
      } else {
        throw std::runtime_error("Timeout waiting for request");
      }
      if (!response.empty()) {
        ret = decode(response);
      }
      if (ret.error.has_value()) {
        throw std::runtime_error(ret.error->message);
      }
      if constexpr (std::is_void_v<ReturnType>) {
        return;
      } else {
        if (!ret.result.has_value()) {
          throw std::runtime_error("No result and no error");
        }
        return ret.result.value();
      }
    }

  private:
    // Timeout for wait on future (default 30s)
    std::chrono::milliseconds _timeout{30000};
    std::shared_ptr<TransportType> _transport;
  };
}
