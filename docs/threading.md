# Threading model {#threading}

Pulse is a reactor: one `pulse::EventManager` per thread waits for socket
readiness, timers and posted tasks, and runs the callbacks for them on that
thread. This page says what may be called from where (CC-01, CC-02, CC-03,
NF-11).

## One loop per thread

- A thread has at most one `EventManager`. Creating a second on the same
  thread fails (`EventManager::current()` returns the existing one).
- `run()` dispatches until `stop()` is called, or until nothing is left when
  `EventManagerOptions::exitWhenIdle` is set. `runOnce(timeout)` runs one
  iteration, so a loop can be driven from an existing main loop.
- Every callback for a handle runs on its loop's thread, one at a time. Code
  that only runs inside callbacks of one loop needs no locks.

## Handles belong to their loop

`TcpServer`, `TcpClient`, `TcpConnection`, `UdpSocket`, `IoWatcher`, `Timer`
and `TimerHandle` belong to the loop they were created on. Call their
methods only on that loop's thread: from a callback, from code that runs
before `run()` on the same thread, or from a task posted to that loop.

Calling them from another thread is undefined behaviour. Debug builds (no
`NDEBUG`) assert on it, so the mistake shows up in tests rather than as a
rare data race in production.

The exceptions, which any thread may call:

| Call | What it does |
| --- | --- |
| `EventManager::post(task)` | Queue `task` to run on the loop thread, in FIFO order (EM-05). |
| `EventManager::dispatch(task)` | Run `task` now if already on the loop thread, else `post()` it (EM-06). |
| `EventManager::stop()` | Make `run()` return after the current iteration (EM-04). |
| `EventManager::isInLoopThread()` | True on the loop's own thread. |
| `TcpConnection::sendFromAnyThread(data)` | Copy `data` and send it on the connection's loop (CC-02). |
| `TcpConnection::id()`, `loop()`, `localEndpoint()`, `peerEndpoint()`, `nativeHandle()` | Fixed when the connection is created. |
| `TcpServer::connectionCount()` | An atomic count, including connections being handed to a pool loop. |
| `pulse::setLogSink()`, `setLogLevel()` | The global logging hooks (CC-13). |

To do anything else from another thread, post it:

```cpp
// On some worker thread:
loop.post([&client, line] {
    if (pulse::TcpConnectionPtr c = client.connection()) c->send(line);
});
```

`examples/chat_client.cpp` uses this pattern to feed lines read from stdin
on a separate thread into the loop.

## Connections are shared pointers

A `TcpConnection` is held by `std::shared_ptr` (`TcpConnectionPtr`). Its
server or client keeps a reference until the connection closes; copy the
pointer to keep it alive longer, for example in a task posted to the loop.
Holding a `TcpConnectionPtr` on another thread is fine; calling its methods
there is not (except those listed above). The connection may be destroyed on
any thread once the last reference goes.

## Several loops: EventLoopThread and EventLoopThreadPool

`EventLoopThread` starts a thread that owns one loop. Its `start(init)`
runs `init` on the new thread before returning, which is where handles for
that loop are created. `EventLoopThreadPool` starts N of them and hands out
their loops round robin (CC-03).

With `TcpServer::setLoopPool(pool)` the server accepts on its own loop and
hands each new socket to the next pool loop (TS-07):

- The connection, and every callback for it (`onAccept` included), lives on
  that pool loop's thread. Callbacks for different connections may run at
  the same time on different threads, so state shared between connections
  needs a lock or must be reached through `post()`.
- Set every callback before `start()`. The pool loops read the server's
  callbacks, so changing them later would race.
- Keep the pool running until the server is destroyed.

## Lifetimes and shutdown

- A loop may be destroyed before the handles created on it. Its destructor
  closes each remaining handle first: connections report
  `pulse::error::loop_destroyed` through `onClose`, and the handles become
  inert, so destroying them later is safe (CC-11).
- `EventLoopThread::stop()` stops and joins the thread, then destroys its
  loop the same way. Never call it from that thread.
- Tasks still queued when a loop is destroyed are dropped without running.
  Posting to a loop that no longer exists is undefined; `EventLoopThread::loop()`
  returns null once the thread has stopped.

## Re-entrancy

- No callback runs inside the call that caused it. `connect()`, `send()`,
  `close()` and `start()` report results later, from the loop: for example,
  `onWriteComplete` fires on a later iteration even when `send()` wrote
  everything at once.
- A handle may be closed or destroyed inside its own callback, and a timer
  cancelled inside its own callback.

## Exceptions

An exception that escapes a callback is caught by the loop and passed to the
handler set with `EventManager::setUnhandledExceptionHandler()`. Without one,
the loop calls `std::terminate()` (CC-08). Built with `-fno-exceptions`, every
error is reported through `std::error_code` instead (PF-12).
