#ifndef NATS_CLIENT_HPP
#define NATS_CLIENT_HPP

#include "interfaces.hpp"
#include "logger.hpp"
#include "nlohmann/json.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <prometheus/counter.h>
#include <prometheus/gauge.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nats/nats.h>

// Configuration bundle for NatsClient
struct NatsConfig {
  std::string m_host;
  int m_port = 0;
  std::string m_subject;
  std::string m_queue_group;
  int m_timeout_ms = 30000;
  // Separate, smaller timeout for the connection handshake so an unreachable
  // host cannot stall connect() for the full request timeout.
  int m_connect_timeout_ms = 5000;
  std::string m_username;
  std::string m_password;
  std::string m_token;
  std::string m_credentials_file;
  bool m_enable_tls = false;
  std::string m_tls_cert_file;
  std::string m_tls_key_file;
  std::string m_tls_ca_cert_file;
};

using NatsHeaders = std::map<std::string, std::string>;

struct NatsReply {
  std::string m_data;
  NatsHeaders m_headers;
};

using NatsMessageCallback =
    std::function<void(const std::string &, const std::string &,
                       const std::string &)>;

// One active subscription. The callback is kept in a shared_ptr that is itself
// heap-allocated: the C NATS delivery handler receives a pointer to that
// shared_ptr (address stays stable across vector reallocations) and copies it
// while a message is being processed, so the callback object outlives both the
// subscription teardown and any in-flight delivery.
struct NatsSubscription {
  natsSubscription *m_sub = nullptr;
  std::unique_ptr<std::shared_ptr<NatsMessageCallback>> m_callback;
  std::string m_subject;
};

// Config bundle + last-error record for NatsClient.
struct NatsErrorState {
  mutable std::mutex m_error_mutex;
  std::string m_last_error;
};

// NATS client for request/response messaging pattern
class NatsClient : public IConnectableClient {
public:
  // Default number of natsConnection_Connect attempts performed by connect().
  static constexpr int kDefaultConnectAttempts = 3;

  explicit NatsClient(const NatsConfig &cfg);

  // Optional metrics binding. The proxy sets it; the worker's own client does
  // not (its counters live in a different registry), hence the pointers.
  struct Metrics {
    prometheus::Counter *m_timeouts = nullptr;
    prometheus::Counter *m_reconnects = nullptr;
    prometheus::Gauge *m_subscriptions = nullptr;
  };
  void set_metrics(const Metrics &metrics);

  ~NatsClient() override;

  // Establishes the connection. max_attempts bounds the number of
  // natsConnection_Connect attempts (>= 1). It is bounded so a caller
  // (publish/request/subscribe/health check) can never block indefinitely when
  // the broker is unreachable; callers that need long-term recovery retry on
  // their own schedule. Setup-option failures (e.g. a bad TLS CA bundle) abort
  // immediately without consuming attempts.
  [[nodiscard]] bool connect(int max_attempts = kDefaultConnectAttempts);

  void disconnect();

  // IConnectableClient interface — checks atomic flag plus live NATS status
  // (RECONNECTING/CLOSED is not "connected" even if the callback hasn't fired).
  bool is_connected() const override;

  // NATS-specific methods

  // Send request and wait for response (synchronous)
  // Returns nullopt on connection/error, empty string on valid empty reply
  std::optional<std::string> request(std::string_view subject,
                                     std::string_view data,
                                     int timeout_ms = 0);

  // Send request with headers, receive reply with headers
  // reply_header_keys: list of header keys to extract from the reply (if empty,
  // extracts none). Returns nullopt on transport/protocol error; an empty-data
  // reply is returned as NatsReply{""}.
  std::optional<NatsReply>
  request_with_headers(std::string_view subject, std::string_view data,
                       const NatsHeaders &headers = {},
                       const std::vector<std::string> &reply_header_keys = {},
                       int timeout_ms = 0);

  // Send request and return the reply plus the worker's consume span id
  // extracted from the reply headers (empty when absent). Shared by the poll
  // service and the DB gateway, which repeated request_with_headers + header
  // lookup. Returns nullopt on transport/protocol error.
  std::optional<std::pair<NatsReply, std::string>>
  request_with_consume_span_id(std::string_view subject,
                               std::string_view data, int timeout_ms = 0);

  // Publish message (fire-and-forget)
  bool publish(std::string_view subject, std::string_view data);

  // Publish message with headers
  bool publish_with_headers(std::string_view subject, std::string_view data,
                            const NatsHeaders &headers);

  // Publish and expose the raw NATS status code. A rejected oversized payload
  // (NATS_MAX_PAYLOAD) only records the error and leaves the healthy
  // connection alone; any other failure marks the client disconnected so the
  // next operation reconnects. The caller still receives the status to
  // distinguish max_payload from transient/connection errors.
  natsStatus publish_status(std::string_view subject, std::string_view data);
  natsStatus
  publish_with_headers_status(std::string_view subject, std::string_view data,
                              const NatsHeaders &headers);

  // Subscribe to subject with callback
  // Callback arguments: subject, data, reply_to
  bool subscribe(std::string_view subject, NatsMessageCallback callback,
                 std::string_view queue_group = "");

  // Subscribe with queue group for load balancing
  bool subscribe_queue(std::string_view subject,
                       std::string_view queue_group,
                       NatsMessageCallback callback);

  // Unsubscribes (and destroys) all active subscriptions.
  void unsubscribe();

  // Drain subscription and connection — waits for in-flight messages
  // timeout_ms: maximum time to wait for drain to complete (0 = no wait)
  bool drain(int timeout_ms = 5000);

  // Health check (returns bool)
  bool check_connection();

  // Ping NATS server via a bounded flush (real round-trip). Returns "PONG" on
  // success, nullopt when the connection is not ready or the flush fails.
  std::optional<std::string> ping();

  // Get last error (nullopt if no error recorded)
  std::optional<std::string> get_last_error() const;

private:
  // Connection/auth/TLS settings snapshot passed in at construction. Read-only
  // after the ctor (NatsConfig is copied wholesale), consumed by
  // setup_options/connect and the Info log.
  NatsConfig m_config;

  // Low-level NATS handles and the mutex serializing connect/disconnect/request
  // against the async callbacks.
  struct Connection {
    natsConnection *m_conn = nullptr;
    natsOptions *m_opts = nullptr;
    mutable std::mutex m_mutex;
    std::condition_variable_any m_op_cv;
    // Number of in-flight NATS operations using m_conn. destroy_connection_locked()
    // waits for it to drop to zero before closing/destroying the handle, so no
    // operation can use a freed natsConnection*. Atomic so release_connection()
    // can decrement/notify without taking m_mutex (avoids deadlock with
    // destroy_connection_locked(), which waits on m_op_cv while holding m_mutex).
    std::atomic<size_t> m_active_ops{0};
    // Exclusive teardown flag: blocks new acquires/subscribes/connects while
    // subscriptions or the connection are being drained/destroyed. Also prevents
    // a reconnect triggered from a delivery callback during drain from
    // re-entering cleanup().
    bool m_closing = false;
  } m_connection;

  struct State {
    std::atomic<bool> m_connected{false};
    std::atomic<bool> m_shutdown{false};
    // The NATS async-callback thread delivers the Closed callback
    // asynchronously after each of our connections is destroyed. Keeping a
    // simple "closed" flag is not enough: a worker thread may open a new
    // connection while the pool is being drained, so several Closed callbacks
    // can be in flight at once (one per created connection). We therefore count
    // created connections and delivered Closed callbacks; the destructor blocks
    // until every created connection has delivered its Closed callback, so no
    // connection-level callback can dereference `this` after the object dies.
    std::atomic<uint64_t> m_connected_instances{0};
    std::atomic<uint64_t> m_closed_callbacks_delivered{0};
    mutable std::mutex m_closed_mutex;
    std::condition_variable m_closed_cv;
  } m_state;

  std::vector<NatsSubscription> m_subscriptions;
  Metrics m_metrics;
  NatsErrorState m_error_state;

  // Builds all NATS options (callbacks, auth, TLS); returns false on any failed
  // option without cleaning up (the next connect() iteration starts with
  // cleanup()). Caller holds m_conn_mutex.
  bool setup_options(const std::string &url);
  // Records error_message and reports failure when a natsOptions_* call
  // returned a non-NATS_OK status (shared by every setup_options step).
  bool require_ok(natsStatus status, const std::string &error_message);
  // NATS option-callback handlers; invoked on the NATS async-callback thread.
  void on_disconnected(natsConnection *nc);
  void on_reconnected(natsConnection *nc);
  void on_async_nats_error(natsStatus err, natsConnection *nc = nullptr);
  void on_closed(natsConnection *nc);
  // C thunks that cast the closure back to NatsClient and delegate. Static
  // members so they convert to plain C callback pointers and can access the
  // private handlers.
  static void disconnected_cb(natsConnection *nc, void *closure);
  static void reconnected_cb(natsConnection *nc, void *closure);
  static void error_cb(natsConnection *nc, natsSubscription *sub,
                       natsStatus err, void *closure);
  static void closed_cb(natsConnection *nc, void *closure);
  // Teardown helpers — caller must hold m_connection.m_mutex (unique_lock so
  // destroy/cleanup can wait for in-flight ops to finish and drain can release
  // it while waiting for delivery callbacks).
  void drain_subscriptions(std::unique_lock<std::mutex> &lock,
                           bool log_success);
  void destroy_subscription_locked();
  void destroy_connection_locked(std::unique_lock<std::mutex> &lock,
                                 bool destroy_opts);
  void teardown_locked(std::unique_lock<std::mutex> &lock, bool destroy_opts);
  void disconnect_locked(std::unique_lock<std::mutex> &lock);
  void cleanup(std::unique_lock<std::mutex> &lock);
  // Blocks until the asynchronously delivered Closed callback has run. The
  // Closed callback is the last callback a connection fires, so waiting for it
  // also guarantees the Disconnected/Reconnected/Error callbacks (queued
  // before it) have been delivered. Bounded to avoid hanging on a connection
  // that never opened.
  void wait_for_closed_callback();
  // Returns the live connection pointer and pins it for the caller: increments
  // m_active_ops so destroy_connection_locked() cannot close/destroy the handle
  // until release_connection() is called. Returns nullptr (and marks the client
  // disconnected) when there is no live connection. Every non-null return MUST
  // be balanced with release_connection().
  natsConnection *acquire_connection(const std::string &operation);
  void release_connection();
  struct ConnPinGuard {
    NatsClient *m_client = nullptr;
    explicit ConnPinGuard(NatsClient *client) : m_client(client) {}
    ~ConnPinGuard() {
      if (m_client != nullptr) {
        m_client->release_connection();
      }
    }
    ConnPinGuard(const ConnPinGuard &) = delete;
    ConnPinGuard &operator=(const ConnPinGuard &) = delete;
    ConnPinGuard(ConnPinGuard &&) = delete;
    ConnPinGuard &operator=(ConnPinGuard &&) = delete;
  };
  // Created (header-carrying) message together with the live connection it must
  // be sent on.
  struct PreparedMessage {
    natsConnection *m_conn = nullptr;
    natsMsg *m_msg = nullptr;
  };
  // Shared prologue of request_impl()/publish_with_headers(): ensures a live
  // connection, creates `data` as a message and applies `headers`. `operation`
  // names the caller in connection-lost logs, `message_kind` completes the error
  // strings ("message" / "request message"). On failure the error is recorded
  // (set_msg_headers destroys the created message) and nullopt is returned.
  std::optional<PreparedMessage>
  prepare_message_with_headers(std::string_view subject, std::string_view data,
                               const NatsHeaders &headers,
                               const std::string &operation,
                               const std::string &message_kind);
  // Shared request path used by request()/request_with_headers()
  std::optional<NatsReply>
  request_impl(std::string_view subject, std::string_view data,
               const NatsHeaders &headers,
               const std::vector<std::string> &reply_header_keys,
               int timeout_ms);
  void set_error(const std::string &error);
  void set_last_error(const std::string &error);
  bool ensure_connected();
  bool mark_disconnected(const std::string &reason);
  // Sets caller-specified headers on a NATS message; on failure destroys the
  // message, records the error (with the operation name), returns false.
  bool set_msg_headers(natsMsg *msg, const NatsHeaders &headers,
                       const std::string &operation);

};

#endif // NATS_CLIENT_HPP