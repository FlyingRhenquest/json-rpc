# C++26 json-rpc

This is the start of a C++26 json-rpc project.

I've done a lot of heavy lifting here already. We have a client and server, requests,
responses and errors. I have some tests and am working on pushing the system to see
where it breaks.

This project requires boost::asio and liburing to be installed, and the CMake file
configures the tests with io_uring support. It downloads reflect-cpp and nvidia's
stdexec library if it can't find them. It also downloads a fixed string library
that I need to check to see if I'm really using anywhere in this project.

# Usage

## Write a Function

    int add(int x, int y) {
        return x + y;
    }

## Create a Server (See TransportTest.cpp roundtrip test for full example)

Server can actually serve multiple functions with different return types and
parameters. Note that reference and pointer types do not work well here,
as we could be calling across process boundaries. You'll get compile time errors
if you try.

    using AddServer = fr::json_rpc::Server<^^add>;
    AddServer addServer;

## Start the server with some boost asio pipes

    boost::asio::io_context serverCtx;
    auto guard = boost::asio::make_work_guard(serverCtx);
    auto server = addServer.start<fr::json_rpc::transports::ServerAsync<AddServer, rx_pipe, tx_pipe>
         (ctx, server_rx, server_tx);

## Create a Client

Client does not have to be in the same process as long as the pipes are connected.
Clients can only proxy a single function, but a single ClientTransport can service
multiple Clients. Also, the function does not have to be defined for the client as
long as you've declared its function signature with an include file or something.

    using ClientTransport = fr::json_rpc::transprots::ClientAsync<rx_pipe, tx_pipe>;
    fr::json_rpc::Client<^^add, ClientTransport> addClient;

## Create a ClientTransport and attach it to the client

    boost::asio::io_context clientCtx;
    auto guard = boost::asio::make_work_guard(clientCtx);
    auto clientTransport = std::make_shared<ClientTransport>(clientCtx, client_rx, client_tx);
    addClient.setTransoirt(clientTransport);

## Call the client with a json_rpc ID

json_rpc ID can be a std::string or an int.

    int result = addClient("addRpcId", 20, 22);
    std::cout << result << std::endl;

## Reset your work guards when you're done with them

    clientGuard.reset();
    serverGuard.reset();

## Todos:

Oh tons of stuff

 * Transports to support things like accepting and processing connections
 * json-rpc Notify support
 * Haven't tested with complex structs as parameters, but that should work
 * Instrumenting objects as RPC services
 * More tests
 * Actually useful examples
 * CMake package integration

## Building

Any c++26 compiler should do (citation needed lol). I'm using the one built with
my [gcc playground project](https://github.com/FlyingRhenquest/gcc_playground)

So I just go:

```
cd build
cmake .. -DCMAKE_TOOLCHAIN_FILE=/usr/local/gcc/toolchain.cmake
make
```
