#include "nats_client.hpp"
#include "json_utils.hpp"
#include "logger.hpp"
#include "nats_compression.hpp"
#include <array>
#include <atomic>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <format>
#include <fstream>
#include <limits>
#include <nats/status.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

// Include NATS C headers
#include <nats/nats.h>
#include <vector>
#include <utility>

namespace {
// Connection-level NATS tuning: wait between reconnect attempts, poll cadence
// while waiting for the async thread to deliver a closed callback, and the
// buffer size natsConnection_GetConnectedUrl expects for the server URL.
constexpr int kNatsReconnectWaitMs = 1000;
constexpr int kClosedCallbackPollIntervalMs = 5;
constexpr int kClosedCallbackTimeoutMs = 3000;
constexpr std::size_t kNatsUrlMaxLength = 256;

// Converts a NATS status to a loggable string, guarding against null text.
std::string nats_status_text(natsStatus status) {
  const char *text = natsStatus_GetText(status);
  return text ? text : "unknown NATS error";
}

natsStatus publish_raw(natsConnection *conn, const std::string &subject,
                       std::string_view data) {
  if (data.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return NATS_MAX_PAYLOAD;
  }
  return natsConnection_Publish(conn, subject.c_str(), data.data(),
                                static_cast<int>(data.size()));
}

// Builds a configuration hint when a NATS connect fails, so the operator sees
// which likely-missing setting to fix. NATS servers that advertise
// tls_required/auth_required in their INFO (e.g. a production broker) silently
// stall a client that never negotiates TLS or sends credentials, surfacing as
// a connect Timeout rather than a clear error. If TLS is disabled on the
// client, or no auth is configured, append an actionable hint to the error.
std::string connect_config_hint(const NatsConfig &config) {
  std::string hint;
  if (!config.m_enable_tls) {
    hint += " the server may require TLS (set NATS_ENABLE_TLS=true and point "
            "NATS_TLS_CA_CERT_FILE at the CA)";
  }
  if (config.m_token.empty() && config.m_username.empty() &&
      config.m_password.empty() && config.m_credentials_file.empty()) {
    if (!hint.empty()) {
      hint += ";";
    }
    hint += " the server may require auth (set NATS_TOKEN or "
            "NATS_USERNAME/NATS_PASSWORD)";
  }
  return hint;
}

// Probes a CA/certificate file and returns a human-readable reason when it
// cannot be opened. Distinguishes the two most common failure modes so the
// operator sees whether the path is wrong or the file is unreadable by the
// runtime user (the container runs as an unprivileged 'app' uid): a missing
// file points to a wrong mount/path, EACCES points to permissions (e.g. a
// 0600 root-owned secret). Returns an empty string when the file opens.
std::string check_file_readable(const std::string &path) {
  if (path.empty()) {
    return "empty path";
  }
  std::ifstream file(path, std::ios::binary);
  if (file.is_open()) {
    return {};
  }
  const int err = errno;
  if (err == ENOENT) {
    return "file not found (missing mount or wrong path)";
  }
  if (err == EACCES) {
    return "permission denied (check file mode/owner; the runtime user is the "
           "unprivileged 'app' uid 10001)";
  }
  return "cannot open: " + std::string(std::strerror(err));
}

// Delivery callback shared by Subscribe/QueueSubscribe: forwards the message
// to the stored std::function callback and destroys the message. The closure is
// a pointer to the shared_ptr stored in NatsSubscription; a local copy is taken
// so the callback object stays alive for the duration of this call even if the
// subscription is being torn down concurrently.
void nats_message_callback(natsConnection *nc, natsSubscription *sub,
                           natsMsg *msg, void *closure) {
  (void)nc;
  (void)sub;
  auto *callback_holder =
      static_cast<std::shared_ptr<NatsMessageCallback> *>(closure);
  if (callback_holder) {
    const NatsMessageCallback callback = **callback_holder;
    if (callback && msg) {
      const char *data = natsMsg_GetData(msg);
      const int len = natsMsg_GetDataLength(msg);
      const char *subject = natsMsg_GetSubject(msg);
      const char *reply = natsMsg_GetReply(msg);
      callback(subject ? subject : "", std::string(data, len),
               reply ? reply : "");
    }
  }
  natsMsg_Destroy(msg);
}

// Reads the connection's last (TLS/IO) error text, if any, as a
// "; last error: ..." suffix to append to a status message.
std::string nats_last_error_suffix(natsConnection *nc) {
  std::string conn_detail;
  if (nc != nullptr) {
    std::array<char, 512> err_buf{};
    if (natsConnection_ReadLastError(nc, err_buf.data(), err_buf.size()) ==
            NATS_OK &&
        err_buf[0] != '\0') {
      conn_detail = std::string("; last error: ") + err_buf.data();
    }
  }
  return conn_detail;
}
} // namespace

NatsClient::NatsClient(const NatsConfig &cfg)
    : m_config(cfg) {
  std::string auth_info;
  std::string auth_type = "none";
  if (!m_config.m_token.empty()) {
    auth_type = "token";
    auth_info += " token=***";
  } else if (!m_config.m_username.empty() || !m_config.m_password.empty()) {
    auth_type = "username/password";
    auth_info += " username=" + m_config.m_username +
                 (m_config.m_password.empty() ? " (password not set)"
                                              : " (password=***)");
  } else if (!m_config.m_credentials_file.empty()) {
    auth_type = "credentials_file";
    auth_info += " creds_file=" + m_config.m_credentials_file;
  }
  if (m_config.m_enable_tls) {
    auth_info += " tls=enabled";
  }

  Logger::info("NATS client created: {}:{} subject={} queue_group={} "
               "auth_type={}{}",
               m_config.m_host, m_config.m_port, m_config.m_subject,
               m_config.m_queue_group, auth_type, auth_info);
}

NatsClient::~NatsClient() {
  try {
    // Prevent any reconnect attempts from a concurrent thread while the
    // connection resources are being torn down.
    m_state.m_shutdown.store(true, std::memory_order_release);
    {
      std::unique_lock lock(m_connection.m_mutex);
      cleanup(lock);
    }
    // natsConnection_Destroy() fires the Closed callback asynchronously on the
    // NATS async-callback thread; block until it has been delivered so it
    // cannot touch this object after the memory is freed (use-after-free).
    wait_for_closed_callback();
    Logger::info("NATS client destroyed");
    // NOLINTNEXTLINE(bugprone-empty-catch) — destructor must not throw
  } catch (...) {
  }
}

void NatsClient::wait_for_closed_callback() {
  // Wait until the Closed callback has been delivered for every connection
  // ever created. This handles connections opened by worker threads during
  // shutdown (each fires its own Closed callback on the async thread).
  const uint64_t expected =
      m_state.m_connected_instances.load(std::memory_order_acquire);
  if (m_state.m_closed_callbacks_delivered.load(std::memory_order_acquire) >=
      expected) {
    return;
  }
  std::unique_lock lock(m_state.m_closed_mutex);
  const bool completed = m_state.m_closed_cv.wait_for(
      lock, std::chrono::milliseconds(kClosedCallbackTimeoutMs),
      [this, expected] {
        return m_state.m_closed_callbacks_delivered.load(
                   std::memory_order_acquire) >= expected;
      });
  if (!completed) {
    const uint64_t delivered_after =
        m_state.m_closed_callbacks_delivered.load(std::memory_order_acquire);
    Logger::warn("NATS closed callback wait timed out after {} ms: "
                 "expected={} delivered={}",
                 kClosedCallbackTimeoutMs, expected, delivered_after);
  }
}

bool NatsClient::connect(int max_attempts) {
  if (m_state.m_shutdown.load(std::memory_order_acquire)) {
    return false;
  }

  const auto url = std::format("nats://{}:{}", m_config.m_host,
                               m_config.m_port);
  bool first_attempt = true;
  const int attempts = std::max(1, max_attempts);

  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (m_state.m_shutdown.load(std::memory_order_acquire)) {
      Logger::warn("NATS connect aborted: shutdown requested");
      return false;
    }

    std::unique_lock lock(m_connection.m_mutex);

    if (m_state.m_shutdown.load(std::memory_order_acquire)) {
      Logger::warn("NATS connect aborted: shutdown requested");
      return false;
    }
    // Another thread may be draining/closing the connection with the mutex
    // temporarily released (natsSubscription_Drain waits for callbacks); wait
    // for it to finish instead of racing it or failing spuriously.
    m_connection.m_op_cv.wait(lock, [this] {
      return !m_connection.m_closing;
    });
    if (m_state.m_shutdown.load(std::memory_order_acquire)) {
      Logger::warn("NATS connect aborted: shutdown requested");
      return false;
    }
    if (m_state.m_connected && m_connection.m_conn != nullptr) {
      return true;
    }

    try {
      cleanup(lock);

      if (!setup_options(url)) {
        return false;
      }

      if (first_attempt) {
        Logger::warn("Waiting for NATS server to become available at {}...",
                     url);
        first_attempt = false;
      }

      const natsStatus s = natsConnection_Connect(&m_connection.m_conn, m_connection.m_opts);
      if (s == NATS_OK) {
        // A new natsConnection will fire its own Closed callback when
        // destroyed; record it so the destructor can wait for the delivery.
        m_state.m_connected_instances.fetch_add(1, std::memory_order_acq_rel);
        m_state.m_connected = true;
        set_last_error("");
        // Log the URL actually dialed by the NATS client (from opts), which may
        // differ from the configured host if DNS/round-robin picked another
        // address during the connect.
        char connected_url[256] = {};
        const natsStatus curl_status = natsConnection_GetConnectedUrl(
            m_connection.m_conn, connected_url, sizeof(connected_url));
        if (curl_status == NATS_OK && connected_url[0] != '\0') {
          Logger::info("Connected to NATS server: {} (dialed: {})", url,
                       connected_url);
        } else {
          Logger::info("Connected to NATS server: {}", url);
        }
        return true;
      }

      m_state.m_connected = false;
      const std::string status_text = nats_status_text(s);
      const std::string hint = connect_config_hint(m_config);
      // The NATS connection object may carry the underlying (TLS/IO) reason
      // that natsConnection_Connect() swallowed into a generic status; read it
      // so the operator sees *why* the handshake/connect stalled.
      const std::string conn_detail = nats_last_error_suffix(m_connection.m_conn);
      set_last_error("Failed to connect to NATS server: " + url + ": " +
                     status_text + conn_detail +
                     (hint.empty() ? "" : " (" + hint + ")"));
      cleanup(lock);
    } catch (const std::exception &e) {
      m_state.m_connected = false;
      set_last_error(std::string("Exception in NATS connect: ") + e.what());
    }

    if (attempt + 1 < attempts) {
      const auto err = get_last_error().value_or("");
      lock.unlock();
      Logger::warn("{}; retrying in 1 second", err);
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  }

  Logger::warn("NATS connect gave up after {} attempt(s): {}", attempts,
               get_last_error().value_or(""));
  return false;
}

// setup_options applies a fixed sequence of natsOptions_* calls where any
// non-NATS_OK status aborts the connect. CHECK_NATS_OK keeps each step on a
// single line instead of a repeated if/return wrapper.
#define CHECK_NATS_OK(EXPR, MSG)                                        \
  do {                                                                  \
    if (!require_ok((EXPR), (MSG))) {                                   \
      return false;                                                     \
    }                                                                   \
  } while (0)

bool NatsClient::require_ok(natsStatus status,
                            const std::string &error_message) {
  if (status != NATS_OK) {
    set_error(error_message);
    return false;
  }
  return true;
}

bool NatsClient::setup_options(const std::string &url) {
  CHECK_NATS_OK(natsOptions_Create(&m_connection.m_opts), "Failed to create NATS options");
  CHECK_NATS_OK(natsOptions_SetURL(m_connection.m_opts, url.c_str()),
                "Failed to set NATS URL: " + url);

  // Enable infinite reconnect attempts and log lifecycle callbacks
  CHECK_NATS_OK(natsOptions_SetAllowReconnect(m_connection.m_opts, true),
                "Failed to enable NATS reconnects");
  CHECK_NATS_OK(natsOptions_SetMaxReconnect(m_connection.m_opts, -1),
                "Failed to configure infinite NATS reconnect attempts");
  CHECK_NATS_OK(natsOptions_SetDisconnectedCB(m_connection.m_opts,
                                              &NatsClient::disconnected_cb,
                                              this),
                "Failed to set NATS disconnected callback");
  CHECK_NATS_OK(natsOptions_SetReconnectedCB(m_connection.m_opts,
                                             &NatsClient::reconnected_cb, this),
                "Failed to set NATS reconnected callback");
  CHECK_NATS_OK(natsOptions_SetErrorHandler(m_connection.m_opts, &NatsClient::error_cb,
                                            this),
                "Failed to set NATS error callback");
  // Retry-on-failed-connect MUST stay disabled: with it enabled,
  // natsConnection_Connect() blocks until the broker becomes reachable (it never
  // returns while the server is down), which hangs the caller while holding
  // m_connection.m_mutex. Instead natsConnection_Connect() returns
  // NATS_NO_SERVERS promptly and connect() drives the (bounded) retry loop.
  // Reconnection of an already-established connection is independent of this
  // flag and still handled by AllowReconnect/MaxReconnect above.
  CHECK_NATS_OK(natsOptions_SetRetryOnFailedConnect(m_connection.m_opts, false, nullptr,
                                                    nullptr),
                "Failed to disable NATS retry-on-failed-connect");
  CHECK_NATS_OK(natsOptions_SetReconnectWait(m_connection.m_opts,
                                             kNatsReconnectWaitMs),
                "Failed to set NATS reconnect wait");
  CHECK_NATS_OK(natsOptions_SetClosedCB(m_connection.m_opts, &NatsClient::closed_cb, this),
                "Failed to set NATS closed callback");
  CHECK_NATS_OK(natsOptions_SetTimeout(
                    m_connection.m_opts, m_config.m_connect_timeout_ms),
                "Failed to set NATS timeout");

  if (!m_config.m_token.empty()) {
    CHECK_NATS_OK(natsOptions_SetToken(m_connection.m_opts, m_config.m_token.c_str()),
                  "Failed to set NATS token");
    Logger::info("NATS authentication type: token");
  } else if (!m_config.m_username.empty() ||
             !m_config.m_password.empty()) {
    CHECK_NATS_OK(natsOptions_SetUserInfo(m_connection.m_opts, m_config.m_username.c_str(),
                                          m_config.m_password.c_str()),
                  "Failed to set NATS username/password");
    Logger::info("NATS authentication type: username/password (user={}{})",
                 m_config.m_username,
                 m_config.m_password.empty() ? ", password not set" : "");
  }

  if (!m_config.m_credentials_file.empty()) {
    CHECK_NATS_OK(
        natsOptions_SetUserCredentialsFromFiles(
            m_connection.m_opts, m_config.m_credentials_file.c_str(), nullptr),
        "Failed to set NATS credentials file: " + m_config.m_credentials_file);
    Logger::info("NATS authentication type: credentials_file ({})",
                 m_config.m_credentials_file);
  }

  // Set TLS configuration
  if (m_config.m_enable_tls) {
    CHECK_NATS_OK(natsOptions_SetSecure(m_connection.m_opts, true),
                  "Failed to enable NATS TLS");

    if (!m_config.m_tls_ca_cert_file.empty()) {
      const std::string ca_reason =
          check_file_readable(m_config.m_tls_ca_cert_file);
      if (!ca_reason.empty()) {
        set_error("Failed to load NATS CA certificate: " +
                  m_config.m_tls_ca_cert_file + " (" + ca_reason + ")");
        Logger::error("NATS CA certificate {} is not readable: {}",
                      m_config.m_tls_ca_cert_file, ca_reason);
        return false;
      }
      CHECK_NATS_OK(natsOptions_LoadCATrustedCertificates(
                        m_connection.m_opts, m_config.m_tls_ca_cert_file.c_str()),
                    "Failed to load NATS CA certificate: " +
                        m_config.m_tls_ca_cert_file);
      Logger::info("NATS CA certificate loaded: {}",
                   m_config.m_tls_ca_cert_file);
    } else {
      // NATS TLS is enabled but the CA path is not set: the client would start
      // TLS without a trust anchor and stall on the handshake. Fail loudly with
      // a clear hint instead of silently skipping the CA.
      const std::string msg =
          "NATS TLS is enabled (NATS_ENABLE_TLS=true) but NATS_TLS_CA_CERT_FILE "
          "is not set: the client cannot verify the NATS server. Set "
          "NATS_TLS_CA_CERT_FILE to the CA bundle (e.g. /etc/nats/certs_nats/"
          "ca.crt) and mount it into the container; without it the TLS "
          "handshake will never complete.";
      set_error(msg);
      Logger::error("{}", msg);
      return false;
    }

    if (!m_config.m_tls_cert_file.empty() &&
        !m_config.m_tls_key_file.empty()) {
      const std::string cert_reason =
          check_file_readable(m_config.m_tls_cert_file);
      const std::string key_reason =
          check_file_readable(m_config.m_tls_key_file);
      if (!cert_reason.empty() || !key_reason.empty()) {
        set_error("Failed to load NATS client certificates: cert=" +
                  m_config.m_tls_cert_file + " (" +
                  (cert_reason.empty() ? "ok" : cert_reason) + "), key=" +
                  m_config.m_tls_key_file + " (" +
                  (key_reason.empty() ? "ok" : key_reason) + ")");
        Logger::error("NATS client cert/key not readable: cert={} ({}), key={} ({})",
                      m_config.m_tls_cert_file,
                      cert_reason.empty() ? "ok" : cert_reason,
                      m_config.m_tls_key_file,
                      key_reason.empty() ? "ok" : key_reason);
        return false;
      }
      CHECK_NATS_OK(natsOptions_LoadCertificatesChain(
                        m_connection.m_opts, m_config.m_tls_cert_file.c_str(),
                        m_config.m_tls_key_file.c_str()),
                    "Failed to load NATS client certificates");
      Logger::info("NATS client certificate chain loaded: cert={}, key={}",
                   m_config.m_tls_cert_file, m_config.m_tls_key_file);
    } else if (!m_config.m_tls_cert_file.empty() ||
               !m_config.m_tls_key_file.empty()) {
      // Only one half of the client cert/key pair is set: the chain cannot be
      // loaded. Fail loudly so the operator sees which env var is missing.
      const std::string missing =
          m_config.m_tls_cert_file.empty() ? "NATS_TLS_CERT_FILE"
                                           : "NATS_TLS_KEY_FILE";
      const std::string set = m_config.m_tls_cert_file.empty()
                                  ? "NATS_TLS_KEY_FILE"
                                  : "NATS_TLS_CERT_FILE";
      const std::string msg =
          "NATS client certificate pair is incomplete: " + missing +
          " is not set but " + set + " is. Both NATS_TLS_CERT_FILE and "
          "NATS_TLS_KEY_FILE must be set together (or both empty) for NATS TLS.";
      set_error(msg);
      Logger::error("{}", msg);
      return false;
    }

    Logger::debug("NATS TLS configuration enabled");
  }

  return true;
}

#undef CHECK_NATS_OK

void NatsClient::on_disconnected(natsConnection *nc) {
  (void)nc;
  // Skip state updates during teardown: the destructor may hold m_connection.m_mutex,
  // and the object may be freed right after the Closed callback is delivered.
  if (!m_state.m_shutdown.load(std::memory_order_acquire)) {
    mark_disconnected("lost connection to NATS server");
  }
}

void NatsClient::set_metrics(const Metrics &metrics) { m_metrics = metrics; }

void NatsClient::on_reconnected(natsConnection *nc) {
  if (!m_state.m_shutdown.load(std::memory_order_acquire)) {
    m_state.m_connected = true;

    std::string connected_url_suffix;
    if (nc != nullptr) {
      std::array<char, kNatsUrlMaxLength> connected_url{};
      if (natsConnection_GetConnectedUrl(nc, connected_url.data(),
                                         connected_url.size()) == NATS_OK &&
          connected_url[0] != '\0') {
        connected_url_suffix = std::string(": ") + connected_url.data();
      }
    }

    if (m_metrics.m_reconnects != nullptr) {
      m_metrics.m_reconnects->Increment();
    }
    Logger::info("NATS reconnected successfully{}", connected_url_suffix);
  }
}

void NatsClient::on_async_nats_error(natsStatus err, natsConnection *nc) {
  const std::string error_text = nats_status_text(err);
  const std::string conn_detail = nats_last_error_suffix(nc);
  const std::string full = "asynchronous NATS error: " + error_text + conn_detail;
  if (!m_state.m_shutdown.load(std::memory_order_acquire)) {
    set_error(full);
  } else {
    Logger::error("{}", full);
  }
}

void NatsClient::on_closed(natsConnection *nc) {
  (void)nc;
  m_state.m_connected = false;
  // This connection's Closed callback has now been delivered on the NATS
  // async-callback thread.
  {
    std::scoped_lock const lock(m_state.m_closed_mutex);
    m_state.m_closed_callbacks_delivered.fetch_add(1, std::memory_order_acq_rel);
  }
  m_state.m_closed_cv.notify_all();
  Logger::error("NATS connection closed permanently");
}

void NatsClient::disconnected_cb(natsConnection *nc, void *closure) {
  auto *client = static_cast<NatsClient *>(closure);
  if (client != nullptr) {
    client->on_disconnected(nc);
  }
}

void NatsClient::reconnected_cb(natsConnection *nc, void *closure) {
  auto *client = static_cast<NatsClient *>(closure);
  if (client != nullptr) {
    client->on_reconnected(nc);
  }
}

void NatsClient::error_cb(natsConnection *nc, natsSubscription *sub,
                          natsStatus err, void *closure) {
  (void)sub;
  auto *client = static_cast<NatsClient *>(closure);
  if (client != nullptr) {
    client->on_async_nats_error(err, nc);
  } else {
    Logger::error("NATS asynchronous error: {}", nats_status_text(err));
  }
}

void NatsClient::closed_cb(natsConnection *nc, void *closure) {
  auto *client = static_cast<NatsClient *>(closure);
  if (client != nullptr) {
    client->on_closed(nc);
  }
}

void NatsClient::disconnect() {
  std::unique_lock lock(m_connection.m_mutex);
  const bool had_connection =
      (m_connection.m_conn != nullptr) || !m_subscriptions.empty() ||
      m_state.m_connected.load(std::memory_order_acquire);
  disconnect_locked(lock);
  if (had_connection) {
    Logger::info("Disconnected from NATS server");
  } else {
    Logger::debug("NATS disconnect skipped: no active connection");
  }
}

void NatsClient::drain_subscriptions(std::unique_lock<std::mutex> &lock,
                                     bool log_success) {
  // natsSubscription_Drain() blocks until in-flight message callbacks return.
  // A callback may call publish()/request() on this client (e.g. a request
  // responder), which acquires m_connection.m_mutex. Holding that mutex while
  // draining would deadlock, so snapshot the handles and drain unlocked.
  struct DrainTarget {
    natsSubscription *m_sub;
    std::string m_subject;
  };
  std::vector<DrainTarget> targets;
  targets.reserve(m_subscriptions.size());
  for (const auto &subscription : m_subscriptions) {
    if (subscription.m_sub) {
      targets.push_back({subscription.m_sub, subscription.m_subject});
    }
  }
  lock.unlock();
  for (const auto &target : targets) {
    const natsStatus s = natsSubscription_Drain(target.m_sub);
    if (s != NATS_OK) {
      Logger::warn("NATS subscription drain failed for subject '{}': {}",
                   target.m_subject, nats_status_text(s));
    } else if (log_success) {
      Logger::info("NATS subscription drained successfully: {}",
                   target.m_subject);
    }
  }
  lock.lock();
}

void NatsClient::destroy_subscription_locked() {
  // Drain must have completed before this point (drain_subscriptions()
  // blocks until in-flight deliveries finish), so destroying the C
  // subscription and freeing the callback holder is safe.
  for (auto &subscription : m_subscriptions) {
    if (subscription.m_sub) {
      natsSubscription_Destroy(subscription.m_sub);
    }
    subscription.m_callback.reset();
  }
  m_subscriptions.clear();
}

void NatsClient::destroy_connection_locked(std::unique_lock<std::mutex> &lock,
                                           bool destroy_opts) {
  // Prevent new operations from pinning the handle while we drain in-flight ones.
  m_connection.m_closing = true;
  // Wait until no in-flight operation is using the connection handle.
  m_connection.m_op_cv.wait(lock, [this] {
    return m_connection.m_active_ops.load(std::memory_order_acquire) == 0;
  });
  if (m_connection.m_conn) {
    natsConnection_Close(m_connection.m_conn);
    natsConnection_Destroy(m_connection.m_conn);
    m_connection.m_conn = nullptr;
  }
  // Destroy options before releasing m_closing so a concurrent connect() cannot
  // configure an options object that teardown is about to free.
  if (destroy_opts && m_connection.m_opts) {
    natsOptions_Destroy(m_connection.m_opts);
    m_connection.m_opts = nullptr;
  }
  m_connection.m_closing = false;
  m_connection.m_op_cv.notify_all();
}

void NatsClient::teardown_locked(std::unique_lock<std::mutex> &lock,
                                 bool destroy_opts) {
  if (m_connection.m_closing) {
    return;
  }
  m_connection.m_closing = true;
  // Drain the subscription first so any in-flight message callback completes
  // before the underlying NATS resources are destroyed (avoids use-after-free).
  drain_subscriptions(lock, false);
  destroy_subscription_locked();
  destroy_connection_locked(lock, destroy_opts);
  m_state.m_connected = false;
}

void NatsClient::disconnect_locked(std::unique_lock<std::mutex> &lock) {
  teardown_locked(lock, false);
}

void NatsClient::cleanup(std::unique_lock<std::mutex> &lock) {
  // NOTE: caller must hold m_connection.m_mutex
  teardown_locked(lock, true);
}

std::optional<std::string> NatsClient::request(std::string_view subject,
                                               std::string_view data,
                                               int timeout_ms) {
  const auto reply = request_impl(subject, data, {}, {}, timeout_ms);
  if (!reply) {
    return std::nullopt;
  }
  if (reply->m_data.empty()) {
    Logger::warn("NatsClient::request: empty reply data for subject '{}'",
                 subject);
    return std::nullopt;
  }
  return reply->m_data;
}

std::optional<NatsClient::PreparedMessage>
NatsClient::prepare_message_with_headers(std::string_view subject,
                                         std::string_view data,
                                         const NatsHeaders &headers,
                                         const std::string &operation,
                                         const std::string &message_kind) {
  if (data.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    set_last_error(std::format("NATS {} too large for subject '{}'",
                               message_kind, subject));
    return std::nullopt;
  }
  if (!ensure_connected()) {
    return std::nullopt;
  }

  natsConnection *conn = acquire_connection(operation);
  if (!conn) {
    return std::nullopt;
  }

  const std::string subject_str(subject);
  natsMsg *msg = nullptr;
  const natsStatus s = natsMsg_Create(&msg, subject_str.c_str(), nullptr,
                                      data.data(),
                                      static_cast<int>(data.size()));
  if (s != NATS_OK) {
    release_connection();
    set_error("Failed to create NATS " + message_kind + " for subject '" +
              std::string(subject) + "'");
    return std::nullopt;
  }

  if (!set_msg_headers(msg, headers, "NATS " + message_kind)) {
    // set_msg_headers destroys msg but does not release the connection pin.
    release_connection();
    return std::nullopt;
  }

  return PreparedMessage{.m_conn = conn, .m_msg = msg};
}

std::optional<NatsReply>
NatsClient::request_impl(std::string_view subject, std::string_view data,
                         const NatsHeaders &headers,
                         const std::vector<std::string> &reply_header_keys,
                         int timeout_ms) {
  const auto prepared = prepare_message_with_headers(
      subject, data, headers, "request", "request message");
  if (!prepared) {
    return std::nullopt;
  }
  ConnPinGuard pin(this);

  natsMsg *reply = nullptr;
  natsStatus s = natsConnection_RequestMsg(
      &reply, prepared->m_conn, prepared->m_msg,
      timeout_ms > 0 ? timeout_ms : m_config.m_timeout_ms);
  natsMsg_Destroy(prepared->m_msg);

  if (s != NATS_OK) {
    const auto error_text = nats_status_text(s);

    if (s == NATS_TIMEOUT && m_metrics.m_timeouts != nullptr) {
      m_metrics.m_timeouts->Increment();
    }

    if (s == NATS_NO_RESPONDERS) {
      set_last_error(std::format("request failed for subject '{}': {}",
                                 subject, error_text));
      return std::nullopt;
    }

    mark_disconnected(
        std::format("request failed for subject '{}': {}", subject, error_text));
    return std::nullopt;
  }

  NatsReply result;
  const char *reply_data = natsMsg_GetData(reply);
  const int reply_len = natsMsg_GetDataLength(reply);
  if (reply_data && reply_len > 0) {
    result.m_data.assign(reply_data, reply_len);
  }

  // Extract requested headers from the reply message
  for (const auto &key : reply_header_keys) {
    const char *value = nullptr;
    s = natsMsgHeader_Get(reply, key.c_str(), &value);
    if (s == NATS_OK && value) {
      result.m_headers[key] = value;
    }
  }

  // Decompress a worker reply advertised as compressed via the X-Compression
  // header (set by L2Worker::send_nats_response_impl when NATS_COMPRESSION is
  // enabled and the payload exceeded the threshold).
  if (!result.m_data.empty()) {
    const char *compression = nullptr;
    s = natsMsgHeader_Get(reply, NatsContract::kCompressionHeader,
                          &compression);
    if (s == NATS_OK && compression && compression[0] != '\0') {
      const std::string compression_mode(compression);
      const auto algo = nats_compression::from_string(compression_mode);
      if (algo != nats_compression::Algorithm::kNone) {
        try {
          result.m_data =
              nats_compression::decompress(algo, result.m_data);
        } catch (const std::exception &e) {
          natsMsg_Destroy(reply);
          Logger::warn("Failed to decompress NATS reply for subject '{}' "
                       "(compression={}): {}",
                       subject, compression_mode, e.what());
          return std::nullopt;
        }
      } else if (compression_mode != "none") {
        natsMsg_Destroy(reply);
        Logger::warn("Unknown X-Compression '{}' in NATS reply for subject "
                     "'{}'; dropping reply",
                     compression_mode, subject);
        return std::nullopt;
      }
    }
  }

  natsMsg_Destroy(reply);
  return result;
}

std::optional<std::pair<NatsReply, std::string>>
NatsClient::request_with_consume_span_id(std::string_view subject,
                                         std::string_view data,
                                         int timeout_ms) {
  const auto reply = request_with_headers(
      subject, data, {}, {NatsContract::kConsumeSpanIdHeader}, timeout_ms);
  if (!reply) {
    return std::nullopt;
  }
  std::string consume_span_id;
  const auto it = reply->m_headers.find(NatsContract::kConsumeSpanIdHeader);
  if (it != reply->m_headers.end() && !it->second.empty()) {
    consume_span_id = it->second;
  }
  return std::pair{std::move(*reply), std::move(consume_span_id)};
}

bool NatsClient::publish(std::string_view subject, std::string_view data) {
  if (!ensure_connected()) {
    return false;
  }

  natsConnection *conn = acquire_connection("publish");
  if (!conn) {
    return false;
  }
  ConnPinGuard pin(this);

  const std::string subject_str(subject);
  natsStatus const s = publish_raw(conn, subject_str, data);
  if (s != NATS_OK) {
    const std::string error = std::format(
        "publish failed for subject '{}': {}", subject, nats_status_text(s));
    if (s == NATS_MAX_PAYLOAD) {
      set_last_error(error);
    } else {
      mark_disconnected(error);
    }
    return false;
  }

  return true;
}

natsStatus NatsClient::publish_status(std::string_view subject,
                                      std::string_view data) {
  if (!ensure_connected()) {
    return NATS_NO_SERVER;
  }
  natsConnection *conn = acquire_connection("publish_status");
  if (!conn) {
    return NATS_NO_SERVER;
  }
  ConnPinGuard pin(this);
  const std::string subject_str(subject);
  const natsStatus s = publish_raw(conn, subject_str, data);
  if (s != NATS_OK) {
    const std::string error = std::format(
        "publish_status failed for subject '{}': {}", subject,
        nats_status_text(s));
    if (s == NATS_MAX_PAYLOAD) {
      set_last_error(error);
    } else {
      mark_disconnected(error);
    }
  }
  return s;
}

natsStatus NatsClient::publish_with_headers_status(
    std::string_view subject, std::string_view data,
    const NatsHeaders &headers) {
  if (data.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    set_last_error(
        std::format("publish_with_headers_status payload too large for "
                    "subject '{}'",
                    subject));
    return NATS_MAX_PAYLOAD;
  }
  const auto prepared = prepare_message_with_headers(
      subject, data, headers, "publish_with_headers_status", "message");
  if (!prepared) {
    return NATS_NO_SERVER;
  }
  ConnPinGuard pin(this);
  const natsStatus s = natsConnection_PublishMsg(prepared->m_conn, prepared->m_msg);
  natsMsg_Destroy(prepared->m_msg);
  if (s != NATS_OK) {
    const std::string error = std::format(
        "publish_with_headers_status failed for subject '{}': {}", subject,
        nats_status_text(s));
    if (s == NATS_MAX_PAYLOAD) {
      set_last_error(error);
    } else {
      mark_disconnected(error);
    }
  }
  return s;
}

bool NatsClient::subscribe(std::string_view subject,
                           NatsMessageCallback callback,
                           std::string_view queue_group) {
  if (!ensure_connected()) {
    return false;
  }

  std::scoped_lock const lock(m_connection.m_mutex);

  if (m_connection.m_closing || !m_connection.m_conn) {
    mark_disconnected("subscribe: connection is null");
    return false;
  }

  NatsSubscription subscription;
  subscription.m_callback =
      std::make_unique<std::shared_ptr<NatsMessageCallback>>(
          std::make_shared<NatsMessageCallback>(std::move(callback)));
  subscription.m_subject = std::string(subject);

  const std::string subject_str(subject);
  const std::string queue_group_str(queue_group);
  natsSubscription *sub = nullptr;
  natsStatus s;
  if (queue_group.empty()) {
    s = natsConnection_Subscribe(&sub, m_connection.m_conn, subject_str.c_str(),
                                 nats_message_callback,
                                 subscription.m_callback.get());
  } else {
    s = natsConnection_QueueSubscribe(
        &sub, m_connection.m_conn, subject_str.c_str(), queue_group_str.c_str(),
        nats_message_callback, subscription.m_callback.get());
  }

  if (s != NATS_OK) {
    set_error("NATS subscribe failed for subject: " + std::string(subject) +
              ": " + nats_status_text(s));
    return false;
  }

  subscription.m_sub = sub;
  m_subscriptions.push_back(std::move(subscription));
  if (m_metrics.m_subscriptions != nullptr) {
    m_metrics.m_subscriptions->Set(
        static_cast<double>(m_subscriptions.size()));
  }

  auto queue_group_info =
      queue_group.empty() ? std::string{} : std::format(" queue_group={}", queue_group);
  Logger::info("Subscribed to NATS subject: {}{}", subject, queue_group_info);
  return true;
}

bool NatsClient::subscribe_queue(std::string_view subject,
                                 std::string_view queue_group,
                                 NatsMessageCallback callback) {
  return subscribe(subject, std::move(callback), queue_group);
}

void NatsClient::unsubscribe() {
  std::unique_lock lock(m_connection.m_mutex);
  if (m_connection.m_closing || m_subscriptions.empty()) {
    return;
  }
  m_connection.m_closing = true;
  const size_t count = m_subscriptions.size();
  // Drain so in-flight handlers finish before the subscriptions are destroyed.
  drain_subscriptions(lock, false);
  destroy_subscription_locked();
  if (m_metrics.m_subscriptions != nullptr) {
    m_metrics.m_subscriptions->Set(
        static_cast<double>(m_subscriptions.size()));
  }
  m_connection.m_closing = false;
  m_connection.m_op_cv.notify_all();
  Logger::info("Unsubscribed from {} NATS subject(s)", count);
}

bool NatsClient::drain(int timeout_ms) {
  std::unique_lock lock(m_connection.m_mutex);
  if (m_connection.m_closing) {
    return false;
  }
  m_connection.m_closing = true;

  // Drain subscription: waits for in-flight message handlers to complete
  drain_subscriptions(lock, true);

  // Drain connection: flushes all pending publishes and waits for
  // acknowledgements. Done unlocked so a delivery callback cannot deadlock
  // trying to pin the connection.
  natsConnection *conn = m_connection.m_conn;
  lock.unlock();
  if (conn) {
    const natsStatus s = natsConnection_DrainTimeout(conn, timeout_ms);
    if (s != NATS_OK) {
      Logger::warn("NATS connection drain failed: {}", nats_status_text(s));
    } else {
      Logger::info("NATS connection drained successfully");
    }
  }
  lock.lock();

  destroy_subscription_locked();
  destroy_connection_locked(lock, false);
  m_state.m_connected = false;

  Logger::info("NATS client drain complete");
  return true;
}

bool NatsClient::check_connection() {
  if (!ensure_connected()) {
    return false;
  }

  std::scoped_lock const lock(m_connection.m_mutex);

  if (!m_connection.m_conn) {
    mark_disconnected("health check: connection is null");
    return false;
  }

  const natsConnStatus status = natsConnection_Status(m_connection.m_conn);
  if (status == NATS_CONN_STATUS_CLOSED ||
      status == NATS_CONN_STATUS_DISCONNECTED ||
      status == NATS_CONN_STATUS_RECONNECTING) {
    m_state.m_connected = false;
    set_last_error(std::format(
        "health check detected non-ready NATS connection status: {}",
        static_cast<int>(status)));
    const auto last_error = get_last_error();
    Logger::warn("NATS health check: {}", last_error.value_or(""));
    return false;
  }

  return true;
}

std::optional<std::string> NatsClient::ping() {
  if (!check_connection()) {
    return std::nullopt;
  }
  natsConnection *conn = acquire_connection("ping");
  if (!conn) {
    return std::nullopt;
  }
  ConnPinGuard pin(this);
  // Bounded round-trip probe (not a no-op status read). Uses connect timeout
  // (or 1000ms fallback) so readiness checks stay fast even when NATS is down.
  const int flush_timeout_ms =
      m_config.m_connect_timeout_ms > 0 ? m_config.m_connect_timeout_ms : 1000;
  const natsStatus s = natsConnection_FlushTimeout(conn, flush_timeout_ms);
  if (s != NATS_OK) {
    mark_disconnected(std::format("ping flush failed: {}", nats_status_text(s)));
    return std::nullopt;
  }
  return std::string("PONG");
}

std::optional<std::string> NatsClient::get_last_error() const {
  std::scoped_lock const lock(m_error_state.m_error_mutex);
  return m_error_state.m_last_error.empty()
             ? std::nullopt
             : std::optional(m_error_state.m_last_error);
}

bool NatsClient::set_msg_headers(natsMsg *msg, const NatsHeaders &headers,
                                 const std::string &operation) {
  for (const auto &[key, value] : headers) {
    const natsStatus s = natsMsgHeader_Set(msg, key.c_str(), value.c_str());
    if (s != NATS_OK) {
      natsMsg_Destroy(msg);
      set_error(std::format("Failed to set header '{}' on {}", key, operation));
      return false;
    }
  }
  return true;
}

bool NatsClient::publish_with_headers(std::string_view subject,
                                      std::string_view data,
                                      const NatsHeaders &headers) {
  if (data.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    set_last_error(std::format("publish_with_headers payload too large for "
                               "subject '{}'",
                               subject));
    return false;
  }
  const auto prepared = prepare_message_with_headers(
      subject, data, headers, "publish_with_headers", "message");
  if (!prepared) {
    return false;
  }
  ConnPinGuard pin(this);

  const natsStatus s =
      natsConnection_PublishMsg(prepared->m_conn, prepared->m_msg);
  natsMsg_Destroy(prepared->m_msg);

  if (s != NATS_OK) {
    const std::string error =
        "publish_with_headers failed for subject '" + std::string(subject) +
        "': " + nats_status_text(s);
    if (s == NATS_MAX_PAYLOAD) {
      set_last_error(error);
    } else {
      mark_disconnected(error);
    }
    return false;
  }

  return true;
}

std::optional<NatsReply> NatsClient::request_with_headers(
    std::string_view subject, std::string_view data,
    const NatsHeaders &headers,
    const std::vector<std::string> &reply_header_keys, int timeout_ms) {
  return request_impl(subject, data, headers, reply_header_keys, timeout_ms);
}

void NatsClient::set_error(const std::string &error) {
  set_last_error(error);
  Logger::error("NATS error: {}", error);
}

void NatsClient::set_last_error(const std::string &error) {
  std::scoped_lock const lock(m_error_state.m_error_mutex);
  m_error_state.m_last_error = error;
}

natsConnection *NatsClient::acquire_connection(const std::string &operation) {
  std::scoped_lock const lock(m_connection.m_mutex);
  if (m_connection.m_closing || !m_connection.m_conn) {
    mark_disconnected(operation + ": connection is null");
    return nullptr;
  }
  m_connection.m_active_ops.fetch_add(1, std::memory_order_acq_rel);
  return m_connection.m_conn;
}

void NatsClient::release_connection() {
  const size_t prev =
      m_connection.m_active_ops.fetch_sub(1, std::memory_order_acq_rel);
  if (prev == 1) {
    // Last in-flight op finished; wake destroy_connection_locked() waiter.
    // Lock the mutex so the notification cannot land in the window where the
    // waiter observed active_ops>0 but has not yet slept on m_op_cv.
    std::scoped_lock const lock(m_connection.m_mutex);
    m_connection.m_op_cv.notify_all();
  }
}

bool NatsClient::is_connected() const {
  if (!m_state.m_connected.load(std::memory_order_acquire)) {
    return false;
  }
  std::scoped_lock const lock(m_connection.m_mutex);
  if (!m_connection.m_conn) {
    return false;
  }
  // natsConnection_IsConnected would require extra call; rely on status if
  // available — RECONNECTING/CLOSED/DRAINING are not "connected".
  const natsConnStatus status = natsConnection_Status(m_connection.m_conn);
  return status == NATS_CONN_STATUS_CONNECTED;
}

bool NatsClient::ensure_connected() {
  if (m_state.m_shutdown.load(std::memory_order_acquire)) {
    return false;
  }
  if (is_connected()) {
    return true;
  }

  Logger::warn("NATS connection is not ready; attempting a single reconnect");
  // A single attempt keeps request/publish/subscribe latency bounded when the
  // broker is down; callers with their own backoff (worker, poll service) drive
  // longer recovery.
  return connect(1);
}

bool NatsClient::mark_disconnected(const std::string &reason) {
  const bool was_connected = m_state.m_connected.exchange(false);
  set_last_error(reason);

  if (was_connected) {
    Logger::error("NATS connection lost: {}", reason);
    Logger::warn(
        "NATS auto-reconnect is active. Waiting for server recovery...");
  } else {
    Logger::warn("NATS still unavailable: {}", reason);
  }

  return false;
}
