# Reverse Proxy & Load Balancer (PSO)

Concurrent Reverse Proxy and Load Balancer server written in C (POSIX/Linux), built for the Operating Systems Design (PSO) course.

The server receives TCP/HTTP requests from clients, distributes them to a group of externally configured backend servers, monitors their health in real time, and handles automatic failover.

## Main Features

* **TCP/HTTP Reverse Proxy**:

  * Reads the client request, opens a TCP connection with a timeout (non-blocking + `poll()`, 2s) to the backend, forwards the request, and sends the response back to the client.

  * For complete HTTP requests, adds the `X-Forwarded-For` header with the client IP and forces `Connection: close`.

  * For plain-text messages (e.g., testing with `nc`), forwards the payload as-is.

* **Three Load Balancing Algorithms** (configured in `config/config.txt`):

  * `round_robin` (default) - cycles through active backends in order.

  * `ip_hash` - deterministic routing based on the `djb2` hash of the client IP (the same client reaches the same backend as long as the set of active servers does not change).

  * `least_conn` - picks the active backend with the fewest currently open connections.

* **Automatic Failover**:

  * If the selected backend fails to connect or write, it is marked `OFFLINE`, and the request is automatically redirected to the next active backend.

  * If no backend is available, the proxy responds with `HTTP/1.1 503 Service Unavailable`.

* **Background Health Check**:

  * A dedicated thread checks all backends every 5 seconds using non-blocking sockets and `poll()` (1.5s timeout), without holding the mutex during network operations.

  * Automatically detects when a backend goes down or comes back online.

* **Internal Monitoring Endpoint (`GET /status`)**:

  * Responds directly with a plain-text report (`HTTP/1.1 200 OK`) showing the active algorithm, total request count, and the backend table (IP, port, status, active connections, served requests).

* **Asynchronous Priority Logging (POSIX Message Queue)**:

  * Events are sent to a POSIX message queue (`/pso_proxy_logs`) with 4 priority levels: `3` (`CRIT` - 503 error), `2` (`WARN` - failover / backend offline), `1` (`INFO` - normal requests / reload / startup), `0` (`SHUTDOWN`).

  * A dedicated thread reads messages in priority order and writes them to `proxy.log` using POSIX calls (`open`, `write`, `close`).

* **Signal Handling**:

  * `SIGHUP`: reloads `config/config.txt` at runtime and immediately runs a health check.

  * `SIGUSR1`: prints the current stats table to the console.

  * `SIGINT`: clean shutdown (drains the stats pipe, stops threads, flushes remaining logs from the queue, and frees resources).

## Architecture and OS Mechanisms

* **Hybrid Concurrency (processes + threads)**:

  * The parent process accepts TCP connections and forks a child process (`fork()`) for each client. `SIGCHLD` and `SIGPIPE` are set to `SIG_IGN` to avoid zombie processes and prevent the server from crashing on abrupt disconnects.

  * Two POSIX threads (`pthread`) run inside the parent process: the Health Check thread and the Logging thread.

* **Shared Memory and Synchronization**:

  * The `LoadBalancer` struct is allocated in anonymous shared memory using `mmap(..., PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0)`.

  * Concurrent access between parent threads and child processes is protected by a `pthread_mutex_t` initialized with `PTHREAD_PROCESS_SHARED`.

* **IPC via Anonymous Pipe**:

  * Child processes send a `StatsMessage` struct (`preferred_idx`, `used_idx`) to the parent through an anonymous pipe with the read end set to `O_NONBLOCK`, which the parent periodically drains to update statistics.

## Project Structure

```
.
├── config/
│   └── config.txt          # Algorithm setting and list of backends (IP PORT)
├── include/
│   └── server.h            # Data structures, constants, and function prototypes
├── src/
│   ├── main.c              # Main loop, mmap, signals, fork(), pipe IPC
│   ├── balancer.c          # Shared mutex and Round-Robin, IP Hash, Least Conn algorithms
│   ├── config.c            # Parsing for config/config.txt
│   ├── health.c            # Health Check thread (non-blocking TCP probe with poll)
│   ├── logger.c            # POSIX priority queue, logging thread, and print_stats
│   ├── proxy.c             # TCP/HTTP forwarding, failover, X-Forwarded-For, GET /status
│   └── backend_dummy.c     # Minimal backend server used for testing
├── Makefile                # Build rules for proxy_server and backend_dummy
└── demo.sh                 # Automated end-to-end test script

```

## Configuration

The `config/config.txt` file sets the load balancing algorithm and the list of backend servers (one per line, in `IP PORT` format). Lines starting with `#` are ignored.

Example:

```
ALGORITHM round_robin
127.0.0.1 8081
127.0.0.1 8082
127.0.0.1 8083

```

Supported values for `ALGORITHM`: `round_robin`, `ip_hash`, `least_conn`.

## Build and Run

### 1. Build

```
make

```

This builds the `proxy_server` (linked with `-pthread -lrt`) and `backend_dummy` binaries. To remove the binaries and `proxy.log`:

```
make clean

```

### 2. Manual Run

Start the test backend servers (in separate terminals or in the background):

```
./backend_dummy 8081 &
./backend_dummy 8082 &
./backend_dummy 8083 &

```

Start the proxy server (default port `8080`, or pass a custom port as an argument):

```
./proxy_server
# or
./proxy_server 9080

```

### 3. Testing and Useful Commands

```
# Send a request through the proxy
curl http://127.0.0.1:8080

# Check live backend status
curl http://127.0.0.1:8080/status

# Reload config/config.txt without stopping the server
kill -SIGHUP $(pidof proxy_server)

# Print stats in the server console
kill -SIGUSR1 $(pidof proxy_server)

# Clean shutdown
kill -SIGINT $(pidof proxy_server)

```

### 4. Automated Demo

The `demo.sh` script builds the project, starts 3 backends and the proxy, and tests: Round-Robin, the `/status` endpoint, failover when a backend stops, automatic recovery via Health Check, `SIGHUP` reload to `least_conn` with concurrent requests, the `503` critical alert, and clean shutdown with `proxy.log` output.

```
chmod +x demo.sh
./demo.sh
# or on a different port:
./demo.sh 9080

```