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
#include <condition_variable>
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
  std::condition_variable doneWithServer;
  std::atomic<bool> running = true;

  std::jthread thread = std::jthread([&](std::stop_token) {
    std::mutex mtx;
    std::unique_lock lock(mtx);
    auto server = addServer.start<fr::json_rpc::transports::ServerAsync<AddServerType, rx_pipe, tx_pipe>>(ctx, server_rx, server_tx);
    doneWithServer.wait(lock, [&](){ return !running; });
    server->shutdown();
    server->join();
  });
  std::string request = addClient.encode("transportTest", 20, 22);
  request.push_back('\n');
  std::string response;
  auto txrx = boost::asio::async_write(client_tx, boost::asio::buffer(request))
    | stdexec::let_value([&](std::size_t /*bytes_written*/) {
              return boost::asio::async_read_until(
                  client_rx, boost::asio::dynamic_buffer(response), '\n');
            });
  stdexec::sync_wait(std::move(txrx));
  auto r = addClient.decode(response);
  boost::system::error_code ignored;
  running = false;
  doneWithServer.notify_all();
  client_rx.close(ignored);
  client_tx.close(ignored);
  guard.reset();
  ASSERT_EQ(r.result, 42);
  ASSERT_EQ(r.id, "transportTest");
}
