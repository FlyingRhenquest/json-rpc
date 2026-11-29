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

#include <gtest/gtest.h>

#include <boost/asio.hpp>
#include <chrono>
#include <exec/static_thread_pool.hpp>
#include <exec/asio/use_sender.hpp>
#include <fr/json-rpc/Client.h>
#include <fr/json-rpc/Server.h>
#include <fr/json-rpc/Transports.h>
#include <mutex>
#include <thread>

int transportTestAdd(int x, int y) {
  return x+y;
}

std::string transportLongRunning() {
  std::this_thread::sleep_for(std::chrono::seconds(5));
  return std::string("I'm awake!");
}

TEST(TransportTest, Server) {
  using AddServerType = fr::json_rpc::Server<^^transportTestAdd>;
  AddServerType addServer;
  fr::json_rpc::Client<^^transportTestAdd> addClient;

  using tx_pipe = exec::asio::use_sender_t::as_default_on_t<boost::asio::writable_pipe>;
  using rx_pipe = exec::asio::use_sender_t::as_default_on_t<boost::asio::readable_pipe>;

  boost::asio::io_context ctx;

  rx_pipe server_rx(ctx);
  tx_pipe server_tx(ctx);
  rx_pipe client_rx(ctx);
  tx_pipe client_tx(ctx);

  boost::asio::connect_pipe(server_rx, client_tx);
  boost::asio::connect_pipe(client_rx, server_tx);

  auto guard = boost::asio::make_work_guard(ctx);

  auto server = addServer.start<fr::json_rpc::transports::ServerAsync<AddServerType, rx_pipe, tx_pipe>>(ctx, server_rx, server_tx);

  std::string request = addClient.encode("transportTest", 20, 22);
  request.push_back('\n');
  std::string response;
  auto txrx = boost::asio::async_write(client_tx, boost::asio::buffer(request))
    | stdexec::let_value([&](std::size_t /*bytes_written*/) {
      return boost::asio::async_read_until(client_rx, boost::asio::dynamic_buffer(response), '\n');
    });
  stdexec::sync_wait(std::move(txrx));
  auto r = addClient.decode(response);
  boost::system::error_code ignored;
  guard.reset();
  ASSERT_EQ(r.result, 42);
  ASSERT_EQ(r.id, "transportTest");
}

TEST(TransportTest, RoundTrip) {
  using tx_pipe = exec::asio::use_sender_t::as_default_on_t<boost::asio::writable_pipe>;
  using rx_pipe = exec::asio::use_sender_t::as_default_on_t<boost::asio::readable_pipe>;
  using AddServerType = fr::json_rpc::Server<^^transportTestAdd, ^^transportLongRunning>;
  using ClientTransport = fr::json_rpc::transports::ClientAsync<rx_pipe, tx_pipe>;

  AddServerType addServer;
  fr::json_rpc::Client<^^transportTestAdd, ClientTransport> addClient;
  fr::json_rpc::Client<^^transportLongRunning, ClientTransport> longRunningClient;

  boost::asio::io_context clientCtx;
  boost::asio::io_context serverCtx;

  rx_pipe server_rx(serverCtx);
  tx_pipe server_tx(serverCtx);
  rx_pipe client_rx(clientCtx);
  tx_pipe client_tx(clientCtx);

  boost::asio::connect_pipe(server_rx, client_tx);
  boost::asio::connect_pipe(client_rx, server_tx);

  auto clientGuard = boost::asio::make_work_guard(clientCtx);
  auto serverGuard = boost::asio::make_work_guard(serverCtx);

  auto server = addServer.start<fr::json_rpc::transports::ServerAsync<AddServerType, rx_pipe, tx_pipe>>(serverCtx, server_rx, server_tx);

  auto clientTransport = std::make_shared<ClientTransport>(clientCtx, client_rx, client_tx);
  addClient.setTransport(clientTransport);
  longRunningClient.setTransport(clientTransport);

  // Make a thread pool to call our functions
  // This tests the routing too, since I'm calling the slowest one first
  exec::static_thread_pool pool{4};
  auto sched = pool.get_scheduler();

  auto callLong = stdexec::schedule(sched)
    | stdexec::then([&](){ return longRunningClient("longRunningId"); });
  auto callAdd = stdexec::schedule(sched)
    | stdexec::then([&](){ return addClient("addId", 8, 12); });

  auto calls = stdexec::when_all(std::move(callLong), std::move(callAdd));

  auto [longResp, addValue] = stdexec::sync_wait(std::move(calls)).value();

  boost::system::error_code ignored;
  clientGuard.reset();
  serverGuard.reset();

  ASSERT_EQ(addValue, 20);
  ASSERT_EQ(longResp, "I'm awake!");
}
