// A simple "Hello, World!" HTTP response server
// Listens on http://localhost:55550/
#ifdef _WIN32
#include <sdkddkver.h>
#endif

#include "tmc/asio/aw_asio.hpp"
#include "tmc/asio/ex_asio.hpp"
#include "tmc/ex_cpu.hpp"
#include "tmc/fork_group.hpp"
#include "tmc/task.hpp"
#include "tmc/topology.hpp"

#ifdef TMC_USE_BOOST_ASIO
#include <boost/asio/basic_socket_acceptor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>

namespace asio = boost::asio;
using boost::system::error_code;
#else
#include <asio/basic_socket_acceptor.hpp>
#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/write.hpp>

using asio::error_code;
#endif

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

using asio::ip::tcp;

const std::string static_response = R"(HTTP/1.1 200 OK
Content-Length: 12
Content-Type: text/plain; charset=utf-8

Hello World!)";

// not safe to accept rvalue reference
// have to accept value so that it gets moved when the coro is constructed
tmc::task<void> handler(auto Socket) {
  char data[4096];
  while (Socket.is_open()) {
    auto d = asio::buffer(data);
    auto [error, n] = co_await Socket.async_read_some(d, tmc::aw_asio);
    if (error) {
      Socket.close();
      co_return;
    }

    auto d2 = asio::buffer(static_response);
    auto [error2, n2] = co_await asio::async_write(Socket, d2, tmc::aw_asio);
    if (error2) {
      Socket.close();
      co_return;
    }
  }
  Socket.shutdown(tcp::socket::shutdown_both);
  Socket.close();
}

static tmc::task<void> accept(uint16_t Port) {
  std::printf("serving on http://localhost:%d/\n", Port);
  asio::basic_socket_acceptor<asio::ip::tcp, asio::io_context::executor_type>
    acceptor(tmc::asio_executor(), {tcp::v4(), Port});

  auto handlers = tmc::fork_group();
  while (true) {
    // Not `auto [error, sock] = co_await ...`: GCC 15 miscompiles tuple-like
    // structured bindings in coroutines (the destructor can be skipped), so
    // bind a named result instead.
    auto result = co_await acceptor.async_accept(tmc::aw_asio);
    auto& [error, sock] = result;
    if (error) {
      break;
    }
    handlers.fork(handler(std::move(sock)));
  }
  // Wait for all running handlers to complete.
  co_await std::move(handlers);
}

int main() {

#ifdef TMC_USE_HWLOC
  // A performance trick - pin the Asio thread to the first cache on the system.
  // This is also where the CPU executor threads will be woken first, so the
  // latency between I/O and CPU threads is reduced.
  tmc::topology::topology_filter f;
  f.set_group_indexes({0});
  tmc::asio_executor().add_partition(f);
  auto topo = tmc::topology::query();

  // Optionally, also pin the CPU executor to the same cache group and leave 1
  // core free for the I/O executor.
  tmc::cpu_executor().add_partition(f).set_thread_count(
    topo.groups[0].core_indexes.size() - 1
  );
#endif

  tmc::asio_executor().init();
  tmc::cpu_executor().init();

  return tmc::async_main([]() -> tmc::task<int> {
    auto acceptors = tmc::fork_group();
    // The default behavior is to submit each I/O call to ASIO, then
    // resume the coroutine back on tmc::cpu_executor(). Although there
    // is some overhead with this thread transition, it still improves
    // overall throughput since the Asio executor doesn't need to
    // process any continuations inline. Additionally, it eliminates
    // any risk of accidentally blocking the I/O thread.
    // On my server, with the core-pinning behavior above (7 CPU threads +
    // 1 Asio thread), this can serve 800k RPS.
    acceptors.fork(accept(55550));

    // This customization runs both the I/O calls and the continuations
    // inline on the single-threaded tmc::asio_executor(). This may
    // improve latency in low load scenarios, but will have worse
    // bandwidth under high load. Additionally, care must be taken to
    // manually offload CPU-bound work to the cpu executor.
    // On my server, this can serve 340k RPS.
    acceptors.fork(accept(55551), tmc::asio_executor());

    co_await std::move(acceptors);

    co_return 0;
  }());
}
