#include "mqtt_durable_store.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_set>
#include "logger.h"
#include "mqtt_append_log.h"
#include "mqtt_log_codec.h"
#include "mqtt_runtime.h"

namespace mqtt {
using journal::AppendLog;
using journal::Decoder;
using journal::Encoder;
using journal::Location;
using Ticket = std::shared_ptr<journal::Completion>;
namespace {
enum Record : uint8_t {
  CONNECT = 1,
  DISCONNECT = 2,
  SUBSCRIBE = 3,
  UNSUBSCRIBE = 4,
  ACK = 5,
  CLAIM = 6,
  HEARTBEAT = 7,
  MESSAGE = 8,
  MESSAGE_WITH_GAPS = 9
};
struct Deferred
{
};
struct MaintenancePause
{
};
size_t subscription_cost(const std::string& filter)
{
  // Bound the flat topic trie as well as the saved filter text, including deeply
  // nested adversarial filters whose per-level nodes dominate their byte length.
  return 256 + filter.size() * 2 + size_t(std::count(filter.begin(), filter.end(), '/')) * 192;
}
struct DeliveryReservation
{
  explicit DeliveryReservation(const std::shared_ptr<std::atomic<size_t>>& counter)
      : counter(counter)
  {
  }
  ~DeliveryReservation() { counter->fetch_sub(bytes); }
  std::shared_ptr<std::atomic<size_t>> counter;
  size_t bytes = 0;
};
DurableStore::Result success()
{
  DurableStore::Result r;
  r.ok = true;
  return r;
}
DurableStore::Result stale()
{
  DurableStore::Result r;
  r.stale = true;
  r.error = "stale persistent connection";
  return r;
}
Location location_read(Decoder& d)
{
  Location p;
  p.segment = d.u64();
  p.offset = d.u64();
  p.serial = d.u64();
  p.size = d.u32();
  return p;
}
std::string checked(const std::string& value)
{
  Encoder e;
  e.u32(journal::checksum(value.data(), value.size()));
  e.data.append(value);
  return e.data;
}
std::string unchecked(const std::string& value)
{
  Decoder d(value);
  auto crc = d.u32();
  auto body = value.substr(4);
  if (journal::checksum(body.data(), body.size()) != crc)
    throw std::runtime_error("checkpoint checksum mismatch");
  return body;
}
}  // namespace
DurableStore::Signal::Signal()
{
  fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (fd_ < 0)
    throw std::runtime_error("persistent notification eventfd unavailable");
}
DurableStore::Signal::~Signal()
{
  if (fd_ >= 0)
    close(fd_);
}
void DurableStore::Signal::notify()
{
  revision_.fetch_add(1, std::memory_order_release);
  uint64_t one = 1;
  (void)::write(fd_, &one, sizeof(one));
}
void DurableStore::Signal::wait(uint64_t observed, int timeout_ms)
{
  uint64_t value;
  while (::read(fd_, &value, sizeof(value)) > 0) {
  }
  if (!(load() != observed)) {
    runtime::current_runtime().wait_readable(fd_, timeout_ms);
  }
}
int64_t DurableStore::now_ms()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

struct DurableStore::Impl
{
  struct Session;
  struct Message
  {
    int64_t id = 0, expires = 0;
    size_t partition = 0;
    size_t references = 0;
    size_t expiry_cursor = 0;
    std::vector<std::weak_ptr<Session>> recipients;
    Location location;
    std::string wire;
    bool committed = false;
  };
  struct DeliveryState
  {
    std::shared_ptr<Message> message;
    uint16_t packet = 0;
    bool attempted = false, started = false, ack_pending = false, claim_pending = false;
  };
  struct Session
  {
    std::string client, owner;
    uint64_t generation = 0, epoch = 0;
    uint32_t expiry = 0;
    int64_t deadline = 0;
    int64_t overflow_sequence = 0;
    int64_t scheduled_expiry = 0;
    bool online = false, busy = false;
    uint16_t next_packet = 1;
    size_t bytes = 0;
    size_t ack_pending_messages_ = 0;
    size_t ack_pending_bytes_ = 0;
    std::map<std::string, journal::StoredSubscription> subscriptions;
    std::map<int64_t, DeliveryState> pending;
    std::unordered_map<uint16_t, int64_t> packets;
    std::unordered_set<uint16_t> live_packet_ids;
    std::vector<int64_t> recovery_acks;
    std::unordered_map<int64_t, uint16_t> recovery_claims;
    std::shared_ptr<Signal> signal;
  };
  struct IndexedSubscription
  {
    std::shared_ptr<Session> session;
    std::string filter;
  };
  struct TopicNode
  {
    std::unordered_map<std::string, size_t> children;
    std::unordered_map<std::string, IndexedSubscription> clients;
  };
  PersistenceConfig config;
  mutable std::mutex mutex;
  std::mutex checkpoint_mutex;
  std::condition_variable stopped;
  bool stopping = false, failed = false, indexing = false;
  std::atomic<bool> frozen{false};
  int lock_fd = -1;
  uint64_t next_id = 0;
  static constexpr uint32_t kFormatVersion = 6;
  uint32_t format_version = kFormatVersion;
  std::atomic<size_t> checkpoint_bytes{0};
  size_t pending = 0, bytes = 0, unique_bytes = 0, requests = 0, request_bytes = 0,
         metadata_bytes = 0, metadata_reserved = 0;
  std::shared_ptr<std::atomic<size_t>> delivery_bytes{new std::atomic<size_t>(0)};
  std::atomic<size_t> subscriptions{0};
  std::atomic<size_t> discarded_denied{0}, discarded_oversize{0}, discarded_malformed{0};
  size_t isolated_sessions = 0, overflow_skipped = 0;
  std::map<std::string, std::shared_ptr<Session>> sessions;
  std::vector<TopicNode> index;
  std::vector<size_t> free_nodes;
  std::map<std::pair<int64_t, int64_t>, std::weak_ptr<Message>> message_expiry;
  std::map<std::pair<int64_t, std::string>, std::weak_ptr<Session>> session_expiry;
  std::vector<std::unique_ptr<AppendLog>> messages, states;
  std::vector<uint64_t> message_cuts, state_cuts;
  struct RetainedItem
  {
    // Immutable once stored: checkpoints and rollbacks share it instead of copying payloads.
    std::shared_ptr<const journal::StoredRetain> record;
    size_t width = 0;
    uint64_t generation = 0;
    // Shared with copies held for rollback, so a restored entry sees its own commit.
    std::shared_ptr<bool> committed = std::make_shared<bool>(false);
  };
  using RetainedMap = std::map<std::string, RetainedItem>;
  RetainedMap retained;
  // Encoded RETAIN width of every entry in retained, and their expiry order.
  // Both are maintained per mutation so a put never walks the whole map.
  size_t retain_bytes = 0;
  std::set<std::pair<int64_t, std::string>> retain_expiry;
  // Latest mutation per topic, including clears that removed the map entry.
  // An older append callback must not resurrect a topic a newer clear removed.
  std::map<std::string, uint64_t> retain_epoch;
  uint64_t next_retain_generation = 1;
  uint64_t retain_cut = 0;
  size_t retain_snapshot_limit = 0;
  std::unique_ptr<AppendLog> retain_log;
  std::thread maintenance;
  explicit Impl(const PersistenceConfig& cfg);
  ~Impl();
  void fail()
  {
    failed = true;
    for (auto& item : sessions)
      if (item.second->signal)
        item.second->signal->notify();
  }
  Result call(const std::function<Ticket(const std::shared_ptr<Result>&)>& fn, bool wait = true,
              bool inspect_unavailable = false, bool no_spin = false)
  {
    auto deferred_now = [](const std::shared_ptr<Result>& r) {
      r->ok = false;
      r->deferred = true;
      r->error = "persistent admission deferred";
      return *r;
    };
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    for (;;) {
      auto r = std::make_shared<Result>();
      Ticket ticket;
      try {
        {
          // A coroutine must never block its event thread behind snapshot work.
          std::unique_lock<std::mutex> guard(mutex, std::try_to_lock);
          if (no_spin && (!guard.owns_lock() || (frozen.load() && !inspect_unavailable)))
            return deferred_now(r);
          if (!guard.owns_lock() && frozen.load())
            throw MaintenancePause();
          if (!guard.owns_lock())
            throw Deferred();
          if ((failed || stopping) && !inspect_unavailable) {
            r->error = "persistent journal unavailable";
            r->stale = true;
            return *r;
          }
          if (frozen && !inspect_unavailable)
            throw MaintenancePause();
          ticket = fn(r);
        }
        if (ticket && wait && !ticket->wait()) {
          r->ok = false;
          r->error = ticket->error;
        }
        if (ticket && !wait)
          r->commit = ticket;
        return *r;
      } catch (const MaintenancePause&) {
        if (no_spin)
          return deferred_now(r);
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        runtime::current_runtime().wait(-1, 0, 1);
      } catch (const Deferred&) {
        if (no_spin)
          return deferred_now(r);
        if (std::chrono::steady_clock::now() >= deadline) {
          r->ok = false;
          r->error = "persistent admission timeout";
          r->quota_exceeded = true;
          return *r;
        }
        runtime::current_runtime().wait(-1, 0, 1);
      } catch (const journal::AdmissionFull& e) {
        r->ok = false;
        r->quota_exceeded = true;
        r->error = e.what();
        return *r;
      } catch (const std::exception& e) {
        r->ok = false;
        r->error = e.what();
        return *r;
      }
    }
  }
  Ticket enqueue(AppendLog& log, std::string data, const AppendLog::Callback& apply,
                 bool wait = true)
  {
    size_t size = data.size() + 256;
    if (size > config.max_request_bytes)
      throw journal::AdmissionFull("persistent request exceeds byte limit");
    if (requests >= config.max_requests || request_bytes > config.max_request_bytes - size ||
        delivery_bytes->load() > config.max_request_bytes - size - request_bytes)
      throw Deferred();
    // Callers hold the state mutex. Writers publish completions after reservations
    // and pending-delivery entries have been installed, and only after fdatasync.
    auto ticket = log.append(
        std::move(data),
        [=](bool ok, const Location& location) {
          std::lock_guard<std::mutex> guard(mutex);
          --requests;
          request_bytes -= size;
          if (!ok)
            fail();
          try {
            apply(ok, location);
          } catch (...) {
            fail();
            throw;
          }
        },
        wait);
    ++requests;
    request_bytes += size;
    return ticket;
  }
  AppendLog& state_log(const std::string& client)
  {
    return *states[journal::topic_hash(client) % states.size()];
  }
  std::shared_ptr<Session> current(const std::string& client, uint64_t epoch)
  {
    std::shared_ptr<Session> ret{};
    auto it = sessions.find(client);
    if (it == sessions.end() || it->second->epoch != epoch || !it->second->online) {
      ret = {};
    } else {
      if (it->second->busy)
        throw Deferred();
      ret = it->second;
    }
    return ret;
  }
  void notify(const std::shared_ptr<Session>& s)
  {
    if (s->signal)
      s->signal->notify();
  }
  size_t session_cost(const std::shared_ptr<Session>& s) const
  {
    return 512 + s->client.size() * 2 + s->owner.size();
  }
  void index_subscription(const std::shared_ptr<Session>& s, const std::string& filter, bool add)
  {
    size_t node = 0, offset = 0;
    std::vector<std::pair<size_t, std::string>> path;
    for (;;) {
      size_t end = filter.find('/', offset);
      std::string level = filter.substr(offset, end == std::string::npos ? end : end - offset);
      auto found = index[node].children.find(level);
      size_t next;
      if (found == index[node].children.end()) {
        if (!add)
          return;
        if (free_nodes.empty()) {
          next = index.size();
          index.emplace_back();
        } else {
          next = free_nodes.back();
          free_nodes.pop_back();
        }
        index[node].children.emplace(level, next);
      } else
        next = found->second;
      path.emplace_back(node, level);
      node = next;
      if (end == std::string::npos)
        break;
      offset = end + 1;
    }
    if (add) {
      index[node].clients[s->client] = IndexedSubscription{s, filter};
      return;
    }
    index[node].clients.erase(s->client);
    for (auto it = path.rbegin(); it != path.rend(); ++it) {
      if (!index[node].clients.empty() || !index[node].children.empty())
        break;
      index[it->first].children.erase(it->second);
      index[node] = TopicNode();
      free_nodes.push_back(node);
      node = it->first;
    }
  }
  void set_subscription(const std::shared_ptr<Session>& s, const std::string& filter,
                        const journal::StoredSubscription& sub, bool remove = false)
  {
    auto previous = s->subscriptions.find(filter);
    if (previous != s->subscriptions.end()) {
      if (previous->second.qos) {
        index_subscription(s, filter, false);
        --subscriptions;
      }
      metadata_bytes -= subscription_cost(filter);
      s->subscriptions.erase(previous);
    }
    if (!remove) {
      s->subscriptions[filter] = sub;
      metadata_bytes += subscription_cost(filter);
      if (sub.qos) {
        index_subscription(s, filter, true);
        ++subscriptions;
      }
    }
  }
  void schedule_session(const std::shared_ptr<Session>& s, int64_t deadline = 0)
  {
    if (s->scheduled_expiry)
      session_expiry.erase({s->scheduled_expiry, s->client});
    s->scheduled_expiry = deadline;
    if (deadline)
      session_expiry[{deadline, s->client}] = s;
  }
  void schedule_message(const std::shared_ptr<Message>& m)
  {
    if (m->references && m->committed && m->expires > 0)
      message_expiry[{m->expires, m->id}] = m;
  }
  void rebuild_indexes()
  {
    size_t count = 0;
    metadata_bytes = 0;
    index.clear();
    index.emplace_back();
    free_nodes.clear();
    message_expiry.clear();
    session_expiry.clear();
    isolated_sessions = 0;
    for (const auto& s : sessions) {
      if (s.second->overflow_sequence)
        ++isolated_sessions;
      metadata_bytes += session_cost(s.second);
      for (const auto& sub : s.second->subscriptions) {
        metadata_bytes += subscription_cost(sub.first);
        if (sub.second.qos) {
          ++count;
          index_subscription(s.second, sub.first, true);
        }
      }
      s.second->scheduled_expiry = 0;
      if (!s.second->online)
        schedule_session(s.second, s.second->deadline);
      for (const auto& delivery : s.second->pending)
        schedule_message(delivery.second.message);
    }
    subscriptions.store(count);
    indexing = true;
  }
  void check_metadata(size_t extra, size_t deliveries, size_t payload = 0)
  {
    extra += metadata_reserved + unique_bytes + payload;
    uint64_t budget = config.max_disk_bytes / 8, overhead = 1024 + config.partitions * 16;
    if (extra > budget || metadata_bytes > budget - extra ||
        metadata_bytes + extra > budget - std::min(budget, overhead) ||
        deliveries > (budget - overhead - metadata_bytes - extra) / 80)
      throw journal::AdmissionFull("persistent metadata/checkpoint capacity exhausted");
    if (metadata_bytes + extra - unique_bytes - payload > config.max_request_bytes * 4ULL)
      throw journal::AdmissionFull("persistent metadata memory limit");
  }
  void reference(const std::shared_ptr<Message>& message, const std::shared_ptr<Session>& s)
  {
    if (!message->references++)
      unique_bytes += message->wire.size();
    message->recipients.push_back(s);
  }
  int forget_ack_pending_(const std::shared_ptr<Session>& session_, DeliveryState& delivery_)
  {
    int ret = 0;
    if (delivery_.ack_pending) {
      --session_->ack_pending_messages_;
      session_->ack_pending_bytes_ -= delivery_.message->wire.size();
      delivery_.ack_pending = false;
    }
    return ret;
  }
  int mark_ack_pending_(const std::shared_ptr<Session>& session_, DeliveryState& delivery_)
  {
    int ret = 0;
    if (!delivery_.ack_pending) {
      delivery_.ack_pending = true;
      ++session_->ack_pending_messages_;
      session_->ack_pending_bytes_ += delivery_.message->wire.size();
    }
    return ret;
  }
  int drop(const std::shared_ptr<Session>& s, std::map<int64_t, DeliveryState>::iterator entry)
  {
    int ret = 0;
    auto& delivery = entry->second;
    const size_t wire_size = delivery.message->wire.size();
    ret = forget_ack_pending_(s, delivery);
    if (!--delivery.message->references) {
      unique_bytes -= wire_size;
      message_expiry.erase({delivery.message->expires, delivery.message->id});
    }
    bytes -= wire_size;
    s->bytes -= wire_size;
    --pending;
    if (delivery.packet) {
      auto p = s->packets.find(delivery.packet);
      if (p != s->packets.end() && p->second == entry->first)
        s->packets.erase(p);
    }
    s->pending.erase(entry);
    return ret;
  }
  struct SessionBacklog
  {
    size_t messages = 0;
    size_t bytes = 0;
    bool ack_pending = false;
  };
  int session_backlog(const Session& s, SessionBacklog& backlog_)
  {
    int ret = 0;
    backlog_.messages = s.pending.size() - s.ack_pending_messages_;
    backlog_.bytes = s.bytes - s.ack_pending_bytes_;
    backlog_.ack_pending = s.ack_pending_messages_ != 0;
    return ret;
  }
  bool session_quota_full(size_t wire_size, const SessionBacklog& backlog)
  {
    return backlog.messages >= config.max_messages_per_session ||
           wire_size > config.max_bytes_per_session ||
           backlog.bytes > config.max_bytes_per_session - wire_size;
  }
  void erase_session(const std::shared_ptr<Session>& s)
  {
    notify(s);
    while (!s->pending.empty())
      drop(s, s->pending.begin());
    schedule_session(s);
    if (indexing) {
      if (s->overflow_sequence)
        --isolated_sessions;
      while (!s->subscriptions.empty())
        set_subscription(s, s->subscriptions.begin()->first, {}, true);
      metadata_bytes -= session_cost(s);
    }
    sessions.erase(s->client);
  }
  void expire(bool startup = false)
  {
    auto now = DurableStore::now_ms();
    if (!startup) {
      // Bound each heartbeat's work independently of unrelated backlog size.
      size_t budget = 256;
      while (budget && !message_expiry.empty() && message_expiry.begin()->first.first <= now) {
        const auto key = message_expiry.begin()->first;
        auto m = message_expiry.begin()->second.lock();
        if (!m) {
          message_expiry.erase(key);
          --budget;
          continue;
        }
        while (budget && m->expiry_cursor < m->recipients.size()) {
          --budget;
          auto s = m->recipients[m->expiry_cursor++].lock();
          if (!s)
            continue;
          auto entry = s->pending.find(m->id);
          if (entry != s->pending.end() && !entry->second.attempted) {
            drop(s, entry);
            notify(s);
          }
        }
        if (m->expiry_cursor == m->recipients.size())
          message_expiry.erase(key);
      }
      budget = 256;
      while (budget && !session_expiry.empty() && session_expiry.begin()->first.first <= now) {
        auto s = session_expiry.begin()->second.lock();
        session_expiry.erase(session_expiry.begin());
        --budget;
        if (!s)
          continue;
        s->scheduled_expiry = 0;
        if (s->busy) {
          schedule_session(s, now + 100);
          continue;
        }
        while (budget && !s->pending.empty()) {
          drop(s, s->pending.begin());
          --budget;
        }
        if (s->pending.empty())
          erase_session(s);
        else
          schedule_session(s, now + 100);
      }
    } else {
      for (auto it = sessions.begin(); it != sessions.end();) {
        auto s = it->second;
        ++it;
        if (startup)
          s->online = false;
        if (!s->busy && !s->online && s->deadline <= now) {
          erase_session(s);
          continue;
        }
        for (auto entry = s->pending.begin(); entry != s->pending.end();) {
          auto old = entry++;
          if (!old->second.attempted && old->second.message->committed &&
              old->second.message->expires > 0 && old->second.message->expires <= now) {
            drop(s, old);
            notify(s);
          }
        }
      }
    }
  }
  uint16_t available_packet(const std::shared_ptr<Session>& s,
                            const std::set<uint16_t>& reserved = {})
  {
    if (s->packets.size() + s->live_packet_ids.size() + reserved.size() >= 65535)
      return 0;
    uint16_t candidate = s->next_packet;
    for (size_t i = 0; i < 65535; ++i) {
      if (!s->packets.count(candidate) && !s->live_packet_ids.count(candidate) &&
          !reserved.count(candidate))
        return candidate;
      candidate = uint16_t(candidate % 65535 + 1);
    }
    return 0;
  }
  DurableStore::PacketIdClaim claim_live(const std::string& client, uint64_t epoch, uint16_t id)
  {
    for (int attempt = 0; attempt < 64; ++attempt) {
      std::unique_lock<std::mutex> guard(mutex, std::try_to_lock);
      if (!guard.owns_lock()) {
        runtime::current_runtime().wait(-1, 0, 1);
        continue;
      }
      try {
        auto s = current(client, epoch);
        if (!s)
          return DurableStore::PacketIdClaim::Absent;
        if (!id || s->packets.count(id) || s->live_packet_ids.count(id))
          return DurableStore::PacketIdClaim::InUse;
        s->live_packet_ids.insert(id);
        return DurableStore::PacketIdClaim::Reserved;
      } catch (const Deferred&) {
        return DurableStore::PacketIdClaim::Busy;
      } catch (const std::bad_alloc&) {
        return DurableStore::PacketIdClaim::Quota;
      }
    }
    return DurableStore::PacketIdClaim::Busy;
  }
  void release_live(const std::string& client, uint64_t epoch, uint16_t id)
  {
    for (int attempt = 0; attempt < 64; ++attempt) {
      std::unique_lock<std::mutex> guard(mutex, std::try_to_lock);
      if (!guard.owns_lock()) {
        runtime::current_runtime().wait(-1, 0, 1);
        continue;
      }
      try {
        auto s = current(client, epoch);
        if (s)
          s->live_packet_ids.erase(id);
        return;
      } catch (const Deferred&) {
        continue;
      }
    }
  }
  struct SubscriptionHit
  {
    std::shared_ptr<Session> session;
    journal::StoredSubscription options;
  };
  std::vector<SubscriptionHit> match(const std::string& topic);
  void mark_overflow(const std::shared_ptr<Session>& s, int64_t sequence)
  {
    if (!(s->overflow_sequence)) {
      s->overflow_sequence = sequence;
      if (indexing)
        ++isolated_sessions;
      notify(s);
      LOG_WARN("Persistent consumer isolated: client {}, first_gap_sequence {}", s->client, sequence);
    }
  }
  void replay_control(const std::string& data, bool acknowledgements);
  std::shared_ptr<Message> decode_message(const std::string& data, size_t partition,
                                          const Location& location, bool attach);
  void apply_retain_record(const std::string& data);
  void restore_retained();
  void erase_retained(RetainedMap::iterator it);
  void set_retained(const std::string& topic, RetainedItem item);
  // Takes the current entry out of the map; the caller restores it on failure.
  std::shared_ptr<RetainedItem> take_retained(const std::string& topic);
  void restore_retained_item(const std::string& topic, uint64_t generation,
                             uint64_t previous_epoch, const std::shared_ptr<RetainedItem>& previous);
  void erase_expired_retained(int64_t now);
  void restore();
  void checkpoint();
  void maintain();
  void heartbeat();
  void validate_state();
};

constexpr uint32_t DurableStore::Impl::kFormatVersion;

DurableStore::Impl::Impl(const PersistenceConfig& cfg) : config(cfg)
{
  if (!config.partitions || config.partitions > 32 || config.segment_bytes < 4096 ||
      config.max_disk_bytes / (config.partitions * 4) < config.segment_bytes ||
      config.max_disk_bytes / 32 < config.segment_bytes || config.checkpoint_interval_ms < 100 || !config.max_bytes_per_session ||
      (config.overflow_policy != "reject" && config.overflow_policy != "isolate"))
    throw std::runtime_error("invalid partition journal configuration");
  lock_fd = open((config.path + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
    if (lock_fd >= 0)
      close(lock_fd);
    throw std::runtime_error("persistent store missing or owned by another broker");
  }
  try {
    journal::ensure_directory(config.path);
    if (access((config.path + "/IMPORTING").c_str(), F_OK) == 0)
      throw std::runtime_error(
          "incomplete offline import; preserve source and retry into a fresh directory");
    auto format = journal::read_file(config.path + "/FORMAT", 4096);
    if (format.empty()) {
      DIR* directory = opendir(config.path.c_str());
      if (!directory)
        throw std::runtime_error("cannot inspect journal directory");
      bool empty = true;
      while (auto* entry = readdir(directory)) {
        std::string name = entry->d_name;
        if (name != "." && name != ".." && name != "FORMAT.tmp")
          empty = false;
      }
      closedir(directory);
      if (!empty)
        throw std::runtime_error("journal FORMAT missing from nonempty directory");
      Encoder e;
      e.text("MQTTS-PARTITION-LOG");
      e.u32(format_version);
      e.u32(uint32_t(config.partitions));
      journal::atomic_file(config.path + "/FORMAT", checked(e.data));
    } else {
      auto body = unchecked(format);
      Decoder d(body);
      if (d.text() != "MQTTS-PARTITION-LOG")
        throw std::runtime_error("invalid journal format");
      format_version = d.u32();
      if ((format_version < 2 || format_version > kFormatVersion) || d.u32() != config.partitions)
        throw std::runtime_error(
            "journal format/partition count differs; offline migration required");
      d.end();
    }
    // max_disk_bytes split: two CHECKPOINT generations 1/4, retain log 1/32, two
    // RETAIN generations 2/32, message and session logs the rest.
    const uint64_t retain_disk = config.max_disk_bytes / 32;
    retain_snapshot_limit = size_t(config.max_disk_bytes / 32);
    size_t disk_per_log =
        size_t((config.max_disk_bytes - config.max_disk_bytes / 4 - retain_disk -
                2 * uint64_t(retain_snapshot_limit)) /
               (2 * config.partitions));
    for (size_t p = 0; p < config.partitions; ++p) {
      messages.emplace_back(new AppendLog(config.path + "/messages-" + std::to_string(p),
                                          config.segment_bytes, disk_per_log));
      states.emplace_back(new AppendLog(config.path + "/sessions-" + std::to_string(p),
                                        config.segment_bytes, disk_per_log));
    }
    message_cuts.resize(config.partitions);
    state_cuts.resize(config.partitions);
    retain_log.reset(new AppendLog(config.path + "/retain", config.segment_bytes, size_t(retain_disk)));
    restore();
    // Subscription tails and checkpoint 5 are not readable by an older binary.
    if (format_version < kFormatVersion) {
      Encoder marker;
      marker.text("MQTTS-PARTITION-LOG");
      marker.u32(kFormatVersion);
      marker.u32(uint32_t(config.partitions));
      journal::atomic_file(config.path + "/FORMAT", checked(marker.data));
      format_version = kFormatVersion;
    }
    maintenance = std::thread(&Impl::maintain, this);
  } catch (...) {
    retain_log.reset();
    messages.clear();
    states.clear();
    close(lock_fd);
    lock_fd = -1;
    throw;
  }
}
DurableStore::Impl::~Impl()
{
  {
    std::lock_guard<std::mutex> guard(mutex);
    stopping = true;
  }
  stopped.notify_all();
  if (maintenance.joinable())
    maintenance.join();
  retain_log.reset();
  messages.clear();
  states.clear();
  if (lock_fd >= 0)
    close(lock_fd);
}
DurableStore::DurableStore(const PersistenceConfig& config) : impl_(new Impl(config)) {}
DurableStore::~DurableStore() = default;
DurableStore::PacketIdClaim DurableStore::claim_live_packet_id(const std::string& client,
                                                                 uint64_t epoch, uint16_t id)
{
  return impl_->claim_live(client, epoch, id);
}

void DurableStore::release_live_packet_id(const std::string& client, uint64_t epoch, uint16_t id)
{
  impl_->release_live(client, epoch, id);
}

bool DurableStore::has_subscriptions() const
{
  return impl_->subscriptions.load() != 0;
}
uint32_t DurableStore::max_session_expiry() const
{
  return impl_->config.max_session_expiry_seconds;
}
DurableStore::Statistics DurableStore::statistics() const
{
  std::lock_guard<std::mutex> guard(impl_->mutex);
  Statistics s;
  s.sessions = impl_->sessions.size();
  s.pending = impl_->pending;
  s.bytes = impl_->bytes;
  s.unique_bytes = impl_->unique_bytes;
  s.checkpoint_bytes = impl_->checkpoint_bytes.load();
  s.isolated_sessions = impl_->isolated_sessions;
  s.overflow_skipped = impl_->overflow_skipped;
  for (const auto& log : impl_->messages)
    s.message_partition_bytes.push_back(log->disk_bytes());
  for (const auto& log : impl_->states)
    s.session_partition_bytes.push_back(log->disk_bytes());
  s.discarded_denied = impl_->discarded_denied.load();
  s.discarded_oversize = impl_->discarded_oversize.load();
  s.discarded_malformed = impl_->discarded_malformed.load();
  const int64_t now = now_ms();
  for (const auto& item : impl_->retained) {
    if (!*item.second.committed)
      continue;
    if (item.second.record->expires_ms > 0 && item.second.record->expires_ms <= now)
      continue;
    ++s.retained;
  }
  s.retain_log_bytes = impl_->retain_log ? impl_->retain_log->disk_bytes() : 0;
  return s;
}
void DurableStore::checkpoint()
{
  impl_->checkpoint();
}

namespace {
bool retain_topic_ok(const std::string& topic)
{
  return !topic.empty() && topic.find('+') == std::string::npos &&
         topic.find('#') == std::string::npos && topic.find('\0') == std::string::npos;
}
}  // namespace

namespace {
size_t journal_text_width(const std::string& value)
{
  return 4 + value.size();
}

void fill_retain_record(journal::StoredRetain& record, const DurableStore::RetainedProperties& properties)
{
  if (properties.payload_format_indicator != 0) {
    record.has_payload_format = true;
    record.payload_format = properties.payload_format_indicator;
  }
  record.content_type = properties.content_type;
  record.response_topic = properties.response_topic;
  record.correlation_data = properties.correlation_data;
  record.user_properties = properties.user_properties;
}

DurableStore::RetainedProperties properties_from_record(const journal::StoredRetain& record)
{
  DurableStore::RetainedProperties properties;
  if (record.has_payload_format)
    properties.payload_format_indicator = record.payload_format;
  properties.content_type = record.content_type;
  properties.response_topic = record.response_topic;
  properties.correlation_data = record.correlation_data;
  properties.user_properties = record.user_properties;
  return properties;
}

size_t retain_property_width(const journal::StoredRetain& item)
{
  size_t bytes = 1;
  if (item.has_payload_format)
    bytes += 1;
  if (!item.content_type.empty())
    bytes += journal_text_width(item.content_type);
  if (!item.response_topic.empty())
    bytes += journal_text_width(item.response_topic);
  if (!item.correlation_data.empty())
    bytes += journal_text_width(item.correlation_data);
  if (!item.user_properties.empty()) {
    bytes += 4;
    for (size_t i = 0; i < item.user_properties.size(); ++i) {
      bytes += journal_text_width(item.user_properties[i].first);
      bytes += journal_text_width(item.user_properties[i].second);
    }
  }
  return bytes;
}

size_t retain_record_width(const journal::StoredRetain& item)
{
  return journal_text_width(item.topic) + 1 + 8 + journal_text_width(item.payload) +
         journal_text_width(item.sender) + retain_property_width(item);
}
}  // namespace

void DurableStore::Impl::erase_retained(RetainedMap::iterator it)
{
  retain_bytes -= it->second.width;
  if (it->second.record->expires_ms > 0)
    retain_expiry.erase({it->second.record->expires_ms, it->first});
  retained.erase(it);
}

void DurableStore::Impl::set_retained(const std::string& topic, RetainedItem item)
{
  item.width = retain_record_width(*item.record);
  auto found = retained.find(topic);
  if (found != retained.end())
    erase_retained(found);
  const int64_t expires_ms = item.record->expires_ms;
  if (expires_ms > 0)
    retain_expiry.insert({expires_ms, topic});
  retain_bytes += item.width;
  retained.emplace(topic, std::move(item));
}

std::shared_ptr<DurableStore::Impl::RetainedItem> DurableStore::Impl::take_retained(
    const std::string& topic)
{
  std::shared_ptr<DurableStore::Impl::RetainedItem> ret{};
  auto found = retained.find(topic);
  if (found == retained.end()) {
    ret = {};
  } else {
    auto previous = std::make_shared<RetainedItem>(found->second);
    erase_retained(found);
    ret = std::move(previous);
  }
  return ret;
}

void DurableStore::Impl::restore_retained_item(const std::string& topic, uint64_t generation,
                                               uint64_t previous_epoch,
                                               const std::shared_ptr<RetainedItem>& previous)
{
  auto epoch = retain_epoch.find(topic);
  if (!(epoch == retain_epoch.end() || epoch->second != generation)) {
    auto found = retained.find(topic);
    if (found != retained.end() && found->second.generation == generation)
      erase_retained(found);
    if (previous_epoch)
      epoch->second = previous_epoch;
    else
      retain_epoch.erase(epoch);
    if (previous && (previous->record->expires_ms == 0 ||
                     previous->record->expires_ms > DurableStore::now_ms()))
      set_retained(topic, *previous);
  }
}

void DurableStore::Impl::erase_expired_retained(int64_t now)
{
  while (!retain_expiry.empty() && retain_expiry.begin()->first <= now) {
    auto found = retained.find(retain_expiry.begin()->second);
    if (found == retained.end()) {
      retain_expiry.erase(retain_expiry.begin());
      continue;
    }
    erase_retained(found);
  }
}

void DurableStore::await(Result& result)
{
  if (result.commit) {
    if (!result.commit->wait() && result.ok) {
      result.ok = false;
      result.error =
          result.commit->error.empty() ? "persistent commit failed" : result.commit->error;
    }
    result.commit.reset();
  }
}

DurableStore::Result DurableStore::put_retained(const std::string& topic, uint8_t qos,
                                                const std::string& payload, const std::string& sender,
                                                int64_t expires_ms, bool wait)
{
  return put_retained(topic, qos, payload, sender, expires_ms, wait, RetainedProperties());
}

DurableStore::Result DurableStore::put_retained(const std::string& topic, uint8_t qos,
                                                const std::string& payload, const std::string& sender,
                                                int64_t expires_ms, bool wait,
                                                const RetainedProperties& properties, bool no_spin)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  if (!retain_topic_ok(topic) || payload.empty() || qos > 2 || expires_ms < 0) {
    Result r;
    r.error = "invalid retained message";
    ret = std::move(r);
  } else {
    auto record = std::make_shared<journal::StoredRetain>();
    record->topic = topic;
    record->qos = qos;
    record->expires_ms = expires_ms;
    record->payload = payload;
    record->sender = sender;
    fill_retain_record(*record, properties);
    const size_t width = retain_record_width(*record);
    const bool expired = expires_ms > 0 && expires_ms <= now_ms();
    Encoder e;
    if (expired)
      journal::write_retain_clear(e, topic);
    else
      journal::write_retain_set(e, *record);
    ret = v.call(
        [&](const std::shared_ptr<Result>& r) -> Ticket {
          *r = success();
          v.erase_expired_retained(now_ms());
          if (!expired) {
            auto current = v.retained.find(topic);
            const size_t replaced = current == v.retained.end() ? 0 : current->second.width;
            const size_t snapshot_bytes = journal_text_width("MQTTS-RETAIN-2") + 8 + 4 + 4 +
                                          v.retain_bytes - replaced + width;
            if (snapshot_bytes > v.retain_snapshot_limit)
              throw journal::AdmissionFull("retain snapshot exceeds reserved disk budget");
          }
          const uint64_t generation = ++v.next_retain_generation;
          auto previous_epoch_it = v.retain_epoch.find(topic);
          const uint64_t previous_epoch =
              previous_epoch_it == v.retain_epoch.end() ? 0 : previous_epoch_it->second;
          // The previous value stays authoritative until this record commits. Every
          // failure below puts it back, so a refused replace never deletes it.
          std::shared_ptr<Impl::RetainedItem> previous = v.take_retained(topic);
          v.retain_epoch[topic] = generation;
          try {
            Impl::RetainedItem item;
            item.record = record;
            item.generation = generation;
            std::shared_ptr<bool> committed = item.committed;
            if (!expired)
              v.set_retained(topic, std::move(item));
            return v.enqueue(
                *v.retain_log, e.data,
                [&v, topic, generation, previous_epoch, previous, committed](bool ok,
                                                                             const Location&) {
                  if (!ok) {
                    v.restore_retained_item(topic, generation, previous_epoch, previous);
                    return;
                  }
                  *committed = true;
                  auto epoch = v.retain_epoch.find(topic);
                  if (epoch != v.retain_epoch.end() && epoch->second == generation &&
                      v.retained.find(topic) == v.retained.end())
                    v.retain_epoch.erase(epoch);
                },
                true);
          } catch (...) {
            v.restore_retained_item(topic, generation, previous_epoch, previous);
            throw;
          }
        },
        wait, false, no_spin);
  }
  return ret;
}

DurableStore::Result DurableStore::clear_retained(const std::string& topic, bool wait, bool no_spin)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  if (!retain_topic_ok(topic)) {
    Result r;
    r.error = "invalid retained topic";
    ret = std::move(r);
  } else {
    Encoder e;
    journal::write_retain_clear(e, topic);
    ret = v.call(
        [&](const std::shared_ptr<Result>& r) -> Ticket {
          *r = success();
          const uint64_t generation = ++v.next_retain_generation;
          auto previous_epoch_it = v.retain_epoch.find(topic);
          const uint64_t previous_epoch =
              previous_epoch_it == v.retain_epoch.end() ? 0 : previous_epoch_it->second;
          std::shared_ptr<Impl::RetainedItem> previous = v.take_retained(topic);
          v.retain_epoch[topic] = generation;
          try {
            return v.enqueue(
                *v.retain_log, e.data,
                [&v, topic, generation, previous_epoch, previous](bool ok, const Location&) {
                  if (!ok) {
                    v.restore_retained_item(topic, generation, previous_epoch, previous);
                    return;
                  }
                  auto epoch = v.retain_epoch.find(topic);
                  if (epoch != v.retain_epoch.end() && epoch->second == generation)
                    v.retain_epoch.erase(epoch);
                },
                true);
          } catch (...) {
            v.restore_retained_item(topic, generation, previous_epoch, previous);
            throw;
          }
        },
        wait, false, no_spin);
  }
  return ret;
}

std::vector<DurableStore::RetainedMessage> DurableStore::retained_messages() const
{
  std::lock_guard<std::mutex> guard(impl_->mutex);
  std::vector<RetainedMessage> out;
  const int64_t now = now_ms();
  for (const auto& item : impl_->retained) {
    const journal::StoredRetain& record = *item.second.record;
    if (!*item.second.committed)
      continue;
    if (record.expires_ms > 0 && record.expires_ms <= now)
      continue;
    RetainedMessage message;
    message.topic = item.first;
    message.qos = record.qos;
    message.payload = record.payload;
    message.sender = record.sender;
    message.expires_ms = record.expires_ms;
    message.properties = properties_from_record(record);
    out.push_back(std::move(message));
  }
  return out;
}

DurableStore::Result DurableStore::enqueue_directed(const std::string& client, uint64_t epoch,
                                                   const std::string& wire, int64_t expires, bool wait)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  ret = v.call(
      [&](const std::shared_ptr<Result>& r) -> Ticket {
        auto found = v.sessions.find(client);
        if (found == v.sessions.end() || !found->second->online) {
          *r = success();
          return {};
        }
        auto s = found->second;
        // A Clean Start takeover after the SUBSCRIBE must not inherit its retained replay.
        if (s->epoch != epoch) {
          *r = success();
          r->stale = true;
          return {};
        }
        if (s->busy)
          throw Deferred();
        *r = success();
        if (expires > 0 && expires <= now_ms()) {
          r->present = true;
          return {};
        }
        if (wire.empty()) {
          r->ok = false;
          r->error = "empty directed publish";
          return {};
        }
        Impl::SessionBacklog backlog;
        v.session_backlog(*s, backlog);
        if (s->overflow_sequence || v.session_quota_full(wire.size(), backlog)) {
          // PUBACK 已收到但确认日志还没落盘时，不能把健康会话算成积压超限。
          if (!s->overflow_sequence && backlog.ack_pending && s->online)
            throw Deferred();
          throw journal::AdmissionFull("persistent client backlog exhausted");
        }
        v.check_metadata(0, v.pending + 1, wire.size());
        if (v.pending >= v.config.max_messages || wire.size() > v.config.max_bytes ||
            v.bytes > v.config.max_bytes - wire.size())
          throw journal::AdmissionFull("persistent message capacity exhausted");
        auto message = std::make_shared<Impl::Message>();
        message->id = ++v.next_id;
        message->expires = expires;
        message->partition = journal::topic_hash(client) % v.messages.size();
        message->wire = wire;
        const uint16_t packet = s->pending.size() < 65535 ? v.available_packet(s) : 0;
        Encoder e;
        e.u8(MESSAGE);
        e.u64(message->id);
        e.u64(expires);
        e.text(wire);
        e.u32(1);
        e.text(s->client);
        e.u64(s->generation);
        e.u32(packet);
        auto ticket = v.enqueue(
            *v.messages[message->partition], std::move(e.data),
            [=, &v](bool ok, const Location& location) {
              if (!ok)
                return;
              message->location = location;
              message->committed = true;
              v.schedule_message(message);
              v.notify(s);
            },
            wait);
        Impl::DeliveryState entry;
        entry.message = message;
        entry.packet = packet;
        s->pending.emplace(message->id, entry);
        v.reference(message, s);
        if (entry.packet) {
          s->packets[entry.packet] = message->id;
          s->next_packet = uint16_t(entry.packet % 65535 + 1);
        }
        s->bytes += wire.size();
        v.bytes += wire.size();
        ++v.pending;
        r->present = true;
        r->accepted_targets = 1;
        return ticket;
      },
      wait);
  return ret;
}

DurableStore::Result DurableStore::connect(const std::string& client, const std::string& owner,
                                           bool clean, uint32_t expiry)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  expiry = std::min(expiry, v.config.max_session_expiry_seconds);
  ret = v.call(
      [&](const std::shared_ptr<Result>& r) -> Ticket {
        auto it = v.sessions.find(client);
        std::shared_ptr<Impl::Session> old = it == v.sessions.end() ? nullptr : it->second;
        if (!old && expiry == 0 && !v.stopping) {
          *r = success();
          return {};
        }
        if (v.failed || v.stopping) {
          r->error = "persistent journal unavailable";
          return {};
        }
        if (v.frozen)
          throw MaintenancePause();
        if (old && old->busy)
          throw Deferred();
        if (old && !old->online && old->deadline <= now_ms()) {
          v.erase_session(old);
          old.reset();
        }
        if (old && old->owner != owner) {
          r->not_authorized = true;
          r->error = "persistent session belongs to another identity";
          return {};
        }
        if (!old && expiry == 0) {
          *r = success();
          return {};
        }
        if (!old && v.sessions.size() >= v.config.max_sessions)
          throw journal::AdmissionFull("persistent session limit");
        if (!old)
          v.check_metadata(512 + client.size() * 2 + owner.size(), v.pending);
        auto s = (old && !clean) ? old : std::make_shared<Impl::Session>();
        uint64_t epoch = ++v.next_id, generation = (old && !clean) ? old->generation : epoch;
        int64_t deadline = now_ms() + int64_t(expiry) * 1000;
        auto signal = std::make_shared<Signal>();
        Encoder e;
        e.u8(CONNECT);
        e.text(client);
        e.text(owner);
        e.u64(generation);
        e.u64(epoch);
        e.u32(expiry);
        e.u64(deadline);
        e.u8(clean);
        auto ticket =
            v.enqueue(v.state_log(client), std::move(e.data), [=, &v](bool ok, const Location&) {
              if (old)
                old->busy = false;
              if (!ok)
                return;
              if (old)
                v.notify(old);
              if (old && clean)
                v.erase_session(old);
              if (clean && expiry == 0) {
                *r = success();
                return;
              }
              s->client = client;
              s->owner = owner;
              s->generation = generation;
              s->epoch = epoch;
              s->expiry = expiry;
              s->deadline = deadline;
              s->online = true;
              s->live_packet_ids.clear();
              v.schedule_session(s);
              s->busy = false;
              s->signal = signal;
              v.sessions[client] = s;
              if (old && clean)
                v.metadata_bytes += v.session_cost(s);
              *r = success();
              r->present = bool(old && !clean);
              r->epoch = epoch;
              r->overflow_sequence = s->overflow_sequence;
              r->revision = signal;
              for (const auto& sub : s->subscriptions)
                r->subscriptions.push_back(sub);
              v.notify(s);
            });
        if (old)
          old->busy = true;
        else {
          s->client = client;
          s->owner = owner;
          s->busy = true;
          v.sessions[client] = s;
          v.metadata_bytes += v.session_cost(s);
        }
        return ticket;
      },
      true, true);
  return ret;
}
DurableStore::Result DurableStore::disconnect(const std::string& client, uint64_t epoch,
                                              int64_t expiry_override)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  ret = v.call([&](const std::shared_ptr<Result>& r) -> Ticket {
    auto s = v.current(client, epoch);
    if (!s) {
      *r = stale();
      return {};
    }
    uint32_t expiry =
        expiry_override < 0
            ? s->expiry
            : uint32_t(std::min<int64_t>(expiry_override, v.config.max_session_expiry_seconds));
    int64_t deadline = now_ms() + int64_t(expiry) * 1000;
    Encoder e;
    e.u8(DISCONNECT);
    e.text(client);
    e.u64(s->generation);
    e.u64(epoch);
    e.u32(expiry);
    e.u64(deadline);
    auto ticket =
        v.enqueue(v.state_log(client), std::move(e.data), [=, &v](bool ok, const Location&) {
          s->busy = false;
          if (!ok)
            return;
          s->online = false;
          s->live_packet_ids.clear();
          s->expiry = expiry;
          s->deadline = deadline;
          if (!expiry)
            v.erase_session(s);
          else {
            v.schedule_session(s, deadline);
            v.notify(s);
          }
          *r = success();
        });
    s->busy = true;
    return ticket;
  });
  return ret;
}
DurableStore::Result DurableStore::subscribe(const std::string& client, uint64_t epoch,
                                             const std::string& filter,
                                             const journal::StoredSubscription& subscription,
                                             bool wait, bool no_spin)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  ret = v.call(
      [&](const std::shared_ptr<Result>& r) -> Ticket {
        auto s = v.current(client, epoch);
        if (!s) {
          *r = stale();
          return {};
        }
        if (subscription.qos > 2 || subscription.retain_handling > 2)
          throw std::runtime_error("invalid stored subscription options");
        if (!s->subscriptions.count(filter) &&
            s->subscriptions.size() >= v.config.max_subscriptions_per_session)
          throw journal::AdmissionFull("persistent subscription limit");
        if (s->overflow_sequence)
          throw journal::AdmissionFull(
              "isolated session requires explicit gap recovery and Clean Start");
        if (!s->subscriptions.count(filter))
          v.check_metadata(subscription_cost(filter), v.pending);
        size_t reservation = s->subscriptions.count(filter) ? 0 : subscription_cost(filter);
        const auto previous = s->subscriptions.find(filter);
        const bool existed = previous != s->subscriptions.end();
        const journal::StoredSubscription previous_sub =
            existed ? previous->second : journal::StoredSubscription();
        Encoder e;
        e.u8(SUBSCRIBE);
        e.text(client);
        e.u64(s->generation);
        journal::write_subscription_record(e, filter, subscription);
        auto ticket =
            v.enqueue(v.state_log(client), std::move(e.data), [=, &v](bool ok, const Location&) {
              v.metadata_reserved -= reservation;
              s->busy = false;
              if (!ok)
                return;
              v.set_subscription(s, filter, subscription);
            });
        v.metadata_reserved += reservation;
        s->busy = true;
        // Admission is success even when the caller does not wait. The callback used to
        // be the only place that set ok, so wait=false looked like a failed subscribe
        // and the handler deleted a subscription the journal was about to commit.
        *r = success();
        r->present = existed;
        if (existed)
          r->subscriptions.emplace_back(filter, previous_sub);
        return ticket;
      },
      wait, false, no_spin);
  return ret;
}
DurableStore::Result DurableStore::unsubscribe(const std::string& client, uint64_t epoch,
                                               const std::string& filter)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  ret = v.call([&](const std::shared_ptr<Result>& r) -> Ticket {
    auto s = v.current(client, epoch);
    if (!s) {
      *r = stale();
      return {};
    }
    Encoder e;
    e.u8(UNSUBSCRIBE);
    e.text(client);
    e.u64(s->generation);
    e.text(filter);
    auto ticket =
        v.enqueue(v.state_log(client), std::move(e.data), [=, &v](bool ok, const Location&) {
          s->busy = false;
          if (!ok)
            return;
          v.set_subscription(s, filter, {}, true);
          *r = success();
        });
    s->busy = true;
    return ticket;
  });
  return ret;
}

std::vector<DurableStore::Impl::SubscriptionHit> DurableStore::Impl::match(
    const std::string& topic)
{
  std::vector<DurableStore::Impl::SubscriptionHit> ret{};
  std::vector<SubscriptionHit> hits;
  auto consider = [&](const IndexedSubscription& indexed) {
    auto found = indexed.session->subscriptions.find(indexed.filter);
    if (found == indexed.session->subscriptions.end() || !found->second.qos)
      return;
    hits.push_back(SubscriptionHit{indexed.session, found->second});
  };
  std::vector<std::pair<size_t, size_t>> todo;
  todo.emplace_back(0, 0);
  while (!todo.empty()) {
    auto item = todo.back();
    todo.pop_back();
    const auto& node = index[item.first];
    bool system = item.first == 0 && !topic.empty() && topic[0] == '$';
    auto hash = node.children.find("#");
    if (!system && hash != node.children.end())
      for (const auto& s : index[hash->second].clients)
        consider(s.second);
    if (item.second > topic.size()) {
      for (const auto& s : node.clients)
        consider(s.second);
      continue;
    }
    size_t end = topic.find('/', item.second),
           next = end == std::string::npos ? topic.size() + 1 : end + 1;
    auto level = topic.substr(item.second, end == std::string::npos ? end : end - item.second);
    auto exact = node.children.find(level);
    if (exact != node.children.end())
      todo.emplace_back(exact->second, next);
    auto plus = node.children.find("+");
    if (!system && plus != node.children.end())
      todo.emplace_back(plus->second, next);
  }
  ret = std::move(hits);
  return ret;
}
DurableStore::Result DurableStore::publish(const std::string& topic, const std::string& wire,
                                           const std::string& sender, int64_t expires,
                                           bool implicit_no_local, bool wait, bool no_spin)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  ret = v.call(
      [&](const std::shared_ptr<Result>& r) -> Ticket {
        *r = success();
        if (expires > 0 && expires <= now_ms())
          return {};
        struct Selected
        {
          std::shared_ptr<Impl::Session> session;
          bool deliver = false;
        };
        std::vector<Selected> selected;
        std::unordered_map<Impl::Session*, size_t> index;
        for (const auto& hit : v.match(topic)) {
          auto found = index.find(hit.session.get());
          if (found == index.end()) {
            if (hit.session->busy)
              throw Deferred();
            if (!(hit.session->online || hit.session->deadline > now_ms()))
              continue;
            index.emplace(hit.session.get(), selected.size());
            selected.push_back(Selected{hit.session, false});
            found = index.find(hit.session.get());
          }
          const bool sender_hit = hit.session->client == sender;
          // No Local is applied per subscription before overlapping filters merge.
          if (!sender_hit || !hit.options.no_local)
            selected[found->second].deliver = true;
        }
        std::vector<std::shared_ptr<Impl::Session>> targets;
        for (const auto& item : selected) {
          if (item.session->client == sender && (implicit_no_local || !item.deliver))
            continue;
          targets.push_back(item.session);
        }
        if (targets.empty())
          return {};
        std::vector<std::shared_ptr<Impl::Session>> active, overflows;
        for (const auto& s : targets) {
          r->targets.push_back(s->client);  // Also exclude isolated consumers from live fallback.
          if (s->overflow_sequence) {
            if (v.config.overflow_policy == "reject")
              throw journal::AdmissionFull("isolated session requires gap recovery");
            continue;
          }
          Impl::SessionBacklog backlog;
          v.session_backlog(*s, backlog);
          const bool full = v.session_quota_full(wire.size(), backlog);
          if (full && backlog.ack_pending && s->online) {
            // 快消费者已经确认，只是确认还在 fdatasync。先等落盘，再决定是否隔离。
            throw Deferred();
          }
          if (full) {
            if (v.config.overflow_policy == "reject")
              throw journal::AdmissionFull("persistent client backlog exhausted");
            overflows.push_back(s);
          } else
            active.push_back(s);
        }
        std::sort(r->targets.begin(), r->targets.end());
        const size_t skipped = targets.size() - active.size();
        targets = std::move(active);
        r->accepted_targets = targets.size();
        if (targets.empty() && overflows.empty()) {
          v.overflow_skipped += skipped;
          return {};
        }
        v.check_metadata(0, v.pending + targets.size(), targets.empty() ? 0 : wire.size());
        if (!targets.empty() && (targets.size() > v.config.max_messages ||
                                 v.pending > v.config.max_messages - targets.size() ||
                                 wire.size() > v.config.max_bytes / targets.size() ||
                                 v.bytes > v.config.max_bytes - wire.size() * targets.size()))
          throw journal::AdmissionFull("persistent message capacity exhausted");
        auto message = std::make_shared<Impl::Message>();
        message->id = ++v.next_id;
        message->expires = expires;
        message->partition = journal::topic_hash(topic) % v.messages.size();
        message->wire = wire;
        Encoder e;
        e.u8(overflows.empty() ? MESSAGE : MESSAGE_WITH_GAPS);
        e.u64(message->id);
        e.u64(expires);
        e.text(wire);
        e.u32(uint32_t(targets.size()));
        std::vector<uint16_t> packets;
        for (const auto& s : targets) {
          uint16_t packet = s->pending.size() < 65535 ? v.available_packet(s) : 0;
          packets.push_back(packet);
          e.text(s->client);
          e.u64(s->generation);
          e.u32(packet);
        }
        if (!overflows.empty()) {
          e.u32(uint32_t(overflows.size()));
          for (const auto& s : overflows) {
            e.text(s->client);
            e.u64(s->generation);
          }
        }
        auto ticket = v.enqueue(*v.messages[message->partition], std::move(e.data),
                                [=, &v](bool ok, const Location& location) {
                                  for (const auto& s : overflows)
                                    s->busy = false;
                                  if (!ok)
                                    return;
                                  for (const auto& s : overflows)
                                    v.mark_overflow(s, message->id);
                                  v.overflow_skipped += skipped;
                                  message->location = location;
                                  message->committed = true;
                                  v.schedule_message(message);
                                  for (const auto& s : targets)
                                    v.notify(s);
                                });
        // Fence this transition until the gap and healthy recipients commit together.
        for (const auto& s : overflows)
          s->busy = true;
        for (size_t i = 0; i < targets.size(); ++i) {
          auto s = targets[i];
          Impl::DeliveryState entry;
          entry.message = message;
          entry.packet = packets[i];
          s->pending.emplace(message->id, entry);
          v.reference(message, s);
          if (entry.packet) {
            s->packets[entry.packet] = message->id;
            s->next_packet = uint16_t(entry.packet % 65535 + 1);
          }
          s->bytes += wire.size();
          v.bytes += wire.size();
          ++v.pending;
        }
        return ticket;
      },
      wait, false, no_spin);
  return ret;
}
DurableStore::Result DurableStore::fetch(const std::string& client, uint64_t epoch, int64_t after,
                                         uint16_t receive_maximum)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  ret = v.call([&](const std::shared_ptr<Result>& r) -> Ticket {
    auto s = v.current(client, epoch);
    if (!s) {
      *r = stale();
      return {};
    }
    *r = success();
    r->overflow_sequence = s->overflow_sequence;
    size_t inflight = 0, returned_bytes = 0;
    auto reservation = std::make_shared<DeliveryReservation>(v.delivery_bytes);
    r->reservation = reservation;
    for (auto it = s->pending.begin(); it != s->pending.end() && it->first <= after; ++it)
      ++inflight;
    size_t limit =
        std::min<size_t>(v.config.max_inflight, receive_maximum ? receive_maximum : 65535);
    std::vector<std::pair<int64_t, uint16_t>> claims;
    std::set<uint16_t> reserved;
    for (auto it = s->pending.upper_bound(after);
         it != s->pending.end() && r->deliveries.size() < 32 && inflight < limit;) {
      auto current = it++;
      auto& entry = current->second;
      auto message = entry.message;
      if (!message->committed || entry.claim_pending)
        break;
      if (!entry.attempted && message->expires > 0 && message->expires <= now_ms()) {
        v.drop(s, current);
        continue;
      }
      size_t budget = v.config.max_request_bytes / 2;
      if (message->wire.size() > budget ||
          v.delivery_bytes->load() > budget - message->wire.size() ||
          v.request_bytes >
              v.config.max_request_bytes - message->wire.size() - v.delivery_bytes->load()) {
        if (r->deliveries.empty()) {
          r->ok = false;
          r->error = "persistent delivery buffer full";
        }
        break;
      }
      v.delivery_bytes->fetch_add(message->wire.size());
      reservation->bytes += message->wire.size();
      Delivery delivery;
      delivery.sequence = message->id;
      delivery.expires = message->expires;
      delivery.wire = message->wire;
      delivery.packet_id = entry.packet;
      delivery.dup = entry.started;
      if (!delivery.packet_id) {
        delivery.packet_id = v.available_packet(s, reserved);
        if (!delivery.packet_id)
          break;
        reserved.insert(delivery.packet_id);
        claims.emplace_back(message->id, delivery.packet_id);
      }
      r->deliveries.push_back(std::move(delivery));
      ++inflight;
      returned_bytes += message->wire.size();
      if (returned_bytes >= 256 * 1024)
        break;
    }
    if (claims.empty()) {
      for (const auto& delivery : r->deliveries)
        s->pending.at(delivery.sequence).attempted = true;
      return {};
    }
    Encoder e;
    e.u8(CLAIM);
    e.text(client);
    e.u64(s->generation);
    e.u32(uint32_t(claims.size()));
    for (const auto& claim : claims) {
      e.u64(claim.first);
      e.u32(claim.second);
    }
    auto ticket =
        v.enqueue(v.state_log(client), std::move(e.data), [=, &v](bool ok, const Location&) {
          if (!ok)
            return;
          for (const auto& claim : claims) {
            auto found = s->pending.find(claim.first);
            if (found == s->pending.end())
              continue;
            found->second.packet = claim.second;
            found->second.claim_pending = false;
          }
          for (const auto& delivery : r->deliveries) {
            auto found = s->pending.find(delivery.sequence);
            if (found != s->pending.end())
              found->second.attempted = true;
          }
          if (s->epoch != epoch)
            *r = stale();
        });
    for (const auto& claim : claims) {
      s->packets[claim.second] = claim.first;
      s->pending.at(claim.first).claim_pending = true;
      s->next_packet = uint16_t(claim.second % 65535 + 1);
    }
    return ticket;
  });
  return ret;
}
DurableStore::Result DurableStore::begin_delivery(const std::string& client, uint64_t epoch,
                                                  int64_t sequence, uint16_t packet_id)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  ret = v.call([&](const std::shared_ptr<Result>& r) -> Ticket {
    auto s = v.current(client, epoch);
    if (!s) {
      *r = stale();
      return {};
    }
    auto it = s->pending.find(sequence);
    if (it == s->pending.end() || it->second.packet != packet_id || it->second.ack_pending) {
      *r = stale();
      return {};
    }
    it->second.started = true;
    *r = success();
    return {};
  });
  return ret;
}

DurableStore::Result DurableStore::acknowledge(const std::string& client, uint64_t epoch,
                                               uint16_t packet_id, bool wait_for_commit)
{
  DurableStore::Result ret{};
  auto& v = *impl_;
  ret = v.call(
      [&](const std::shared_ptr<Result>& r) -> Ticket {
        auto s = v.current(client, epoch);
        if (!s) {
          *r = stale();
          return {};
        }
        *r = success();
        auto p = s->packets.find(packet_id);
        if (p == s->packets.end())
          return {};
        auto found = s->pending.find(p->second);
        if (found == s->pending.end() || !found->second.attempted)
          return {};
        r->present = true;
        if (found->second.ack_pending) {
          if (wait_for_commit)
            throw Deferred();
          return {};
        }
        int64_t id = found->first;
        Encoder e;
        e.u8(ACK);
        e.text(client);
        e.u64(s->generation);
        e.u64(id);
        e.u32(packet_id);
        auto ticket = v.enqueue(
            v.state_log(client), std::move(e.data),
            [=, &v](bool ok, const Location&) {
              if (!ok)
                return;
              auto item = s->pending.find(id);
              if (item != s->pending.end())
                v.drop(s, item);
              v.notify(s);
            },
            wait_for_commit);
        v.mark_ack_pending_(s, found->second);
        return ticket;
      },
      wait_for_commit);
  return ret;
}

DurableStore::Result DurableStore::discard(const std::string& client, uint64_t epoch,
                                           uint16_t packet_id, DiscardReason reason)
{
  // The exact delivery's removal is durable before the pump advances. Never
  // count a failed disk write or an already removed packet as a discard.
  auto result = acknowledge(client, epoch, packet_id);
  if (result.ok && result.present) {
    const char* label = "malformed";
    if (reason == DiscardReason::NotAuthorized) {
      ++impl_->discarded_denied;
      label = "not_authorized";
    } else if (reason == DiscardReason::PacketTooLarge) {
      ++impl_->discarded_oversize;
      label = "packet_too_large";
    } else {
      ++impl_->discarded_malformed;
    }
    LOG_WARN("Durable delivery discarded: client {}, epoch {}, packet {}, reason {}", client, epoch,
             packet_id, label);
  }
  return result;
}

void DurableStore::Impl::replay_control(const std::string& data, bool acknowledgements)
{
  Decoder d(data);
  uint8_t kind = d.u8();
  if (kind < CONNECT || kind > HEARTBEAT)
    throw std::runtime_error("invalid session journal record");
  if (!(acknowledgements != (kind == ACK || kind == CLAIM))) {
    if (kind == HEARTBEAT) {
      uint32_t count = d.u32();
      for (uint32_t i = 0; i < count; ++i) {
        auto name = d.text();
        auto generation = d.u64(), epoch = d.u64();
        int64_t deadline = d.u64();
        auto found = sessions.find(name);
        if (found != sessions.end() && found->second->generation == generation &&
            found->second->epoch == epoch && found->second->online)
          found->second->deadline = deadline;
      }
      d.end();
    } else {
      auto name = d.text();
      if (kind == CONNECT) {
        auto owner = d.text();
        auto generation = d.u64(), epoch = d.u64();
        auto expiry = d.u32();
        int64_t deadline = d.u64();
        bool clean = d.u8();
        d.end();
        if (!generation || !epoch)
          throw std::runtime_error("invalid session generation");
        next_id = std::max(next_id, std::max(generation, epoch));
        auto found = sessions.find(name);
        std::shared_ptr<Session> s = found == sessions.end() ? nullptr : found->second;
        if (s && (clean || s->generation != generation)) {
          erase_session(s);
          s.reset();
        }
        if (!(clean && !expiry)) {
          if (!s)
            s = std::make_shared<Session>();
          s->client = name;
          s->owner = owner;
          s->generation = generation;
          s->epoch = epoch;
          s->expiry = expiry;
          s->deadline = deadline;
          s->online = true;
          sessions[name] = s;
        }
      } else {
        auto generation = d.u64();
        auto found = sessions.find(name);
        auto s = (found != sessions.end() && found->second->generation == generation)
                     ? found->second
                     : nullptr;
        if (kind == DISCONNECT) {
          auto epoch = d.u64();
          auto expiry = d.u32();
          int64_t deadline = d.u64();
          if (s && s->epoch == epoch) {
            s->expiry = expiry;
            s->deadline = deadline;
            s->online = false;
            if (!expiry)
              erase_session(s);
          }
        } else if (kind == SUBSCRIBE) {
          auto filter = d.text();
          journal::StoredSubscription sub;
          sub.qos = d.u8();
          if (sub.qos > 2)
            throw std::runtime_error("invalid stored subscription QoS");
          journal::read_legacy_subscription_options(d, sub);
          if (s)
            s->subscriptions[filter] = sub;
        } else if (kind == UNSUBSCRIBE) {
          auto filter = d.text();
          if (s)
            s->subscriptions.erase(filter);
        } else if (kind == ACK) {
          int64_t id = d.u64();
          uint32_t packet = d.u32();
          if (!packet || packet > 65535)
            throw std::runtime_error("invalid stored ACK packet");
          if (s) {
            auto entry = s->pending.find(id);
            if (entry != s->pending.end()) {
              if (entry->second.packet != packet)
                throw std::runtime_error("stored ACK refers to a different packet");
              drop(s, entry);
            } else
              s->recovery_acks.push_back(id);
            s->recovery_claims.erase(id);
          }
        } else if (kind == CLAIM) {
          uint32_t count = d.u32();
          for (uint32_t i = 0; i < count; ++i) {
            int64_t id = d.u64();
            uint32_t packet = d.u32();
            if (!packet || packet > 65535)
              throw std::runtime_error("invalid stored packet claim");
            if (s) {
              auto entry = s->pending.find(id);
              if (entry != s->pending.end())
                entry->second.packet = uint16_t(packet);
              else
                s->recovery_claims[id] = uint16_t(packet);
            }
          }
        }
        d.end();
      }
    }
  }
}
std::shared_ptr<DurableStore::Impl::Message> DurableStore::Impl::decode_message(
    const std::string& data, size_t partition, const Location& location, bool attach)
{
  Decoder d(data);
  const auto kind = d.u8();
  if (kind != MESSAGE && kind != MESSAGE_WITH_GAPS)
    throw std::runtime_error("invalid message journal record");
  auto m = std::make_shared<Message>();
  m->id = d.u64();
  m->expires = d.u64();
  m->wire = d.text();
  m->partition = partition;
  m->location = location;
  m->committed = true;
  if (m->id <= 0)
    throw std::runtime_error("invalid stored message sequence");
  next_id = std::max(next_id, uint64_t(m->id));
  uint32_t count = d.u32();
  for (uint32_t i = 0; i < count; ++i) {
    auto name = d.text();
    auto generation = d.u64();
    uint32_t packet = d.u32();
    if (packet > 65535)
      throw std::runtime_error("invalid stored packet identifier");
    auto found = sessions.find(name);
    if (!attach || found == sessions.end() || found->second->generation != generation)
      continue;
    auto s = found->second;
    if (std::binary_search(s->recovery_acks.begin(), s->recovery_acks.end(), m->id))
      continue;
    auto claim = s->recovery_claims.find(m->id);
    if (claim != s->recovery_claims.end())
      packet = claim->second;
    if (!packet && m->expires > 0 && m->expires <= DurableStore::now_ms())
      continue;
    DeliveryState entry;
    entry.message = m;
    entry.packet = uint16_t(packet);
    entry.attempted = entry.started = packet != 0;
    if (!s->pending.emplace(m->id, entry).second)
      throw std::runtime_error("duplicate journal message identity");
    reference(m, s);
    ++pending;
    bytes += m->wire.size();
    s->bytes += m->wire.size();
  }
  if (kind == MESSAGE_WITH_GAPS) {
    const auto gaps = d.u32();
    if (gaps > config.max_sessions)
      throw std::runtime_error("invalid journal overflow count");
    for (uint32_t i = 0; i < gaps; ++i) {
      const auto client = d.text();
      const auto generation = d.u64();
      const auto found = sessions.find(client);
      if (attach && found != sessions.end() && found->second->generation == generation)
        mark_overflow(found->second, m->id);
    }
  }
  d.end();
  return m;
}
void DurableStore::Impl::apply_retain_record(const std::string& data)
{
  Decoder d(data);
  bool cleared = false;
  auto record = journal::read_retain_record(d, cleared);
  if (cleared || (record.expires_ms > 0 && record.expires_ms <= DurableStore::now_ms())) {
    auto found = retained.find(record.topic);
    if (found != retained.end())
      erase_retained(found);
  } else {
    const std::string topic = record.topic;
    RetainedItem item;
    item.record = std::make_shared<journal::StoredRetain>(std::move(record));
    *item.committed = true;
    set_retained(topic, std::move(item));
  }
}
void DurableStore::Impl::restore_retained()
{
  retained.clear();
  retain_expiry.clear();
  retain_bytes = 0;
  retain_epoch.clear();
  retain_cut = 0;
  auto file = journal::read_file(config.path + "/RETAIN", retain_snapshot_limit);
  if (!file.empty()) {
    auto body = unchecked(file);
    Decoder d(body);
    const std::string magic = d.text();
    const bool with_properties = magic == "MQTTS-RETAIN-2";
    if (magic != "MQTTS-RETAIN-1" && !with_properties)
      throw std::runtime_error("retain snapshot format mismatch");
    retain_cut = d.u64();
    uint32_t count = d.u32();
    for (uint32_t i = 0; i < count; ++i) {
      auto record = std::make_shared<journal::StoredRetain>();
      record->topic = d.text();
      record->qos = d.u8();
      record->expires_ms = static_cast<int64_t>(d.u64());
      record->payload = d.text();
      record->sender = d.text();
      if (with_properties)
        journal::read_retain_properties(d, *record);
      if (!retain_topic_ok(record->topic) || record->qos > 2 || record->expires_ms < 0 ||
          record->payload.empty())
        throw std::runtime_error("invalid retain snapshot");
      if (record->expires_ms > 0 && record->expires_ms <= DurableStore::now_ms())
        continue;
      RetainedItem item;
      item.record = record;
      *item.committed = true;
      set_retained(record->topic, std::move(item));
    }
    d.end();
  }
  // Journals written before retain persistence have no log yet. AppendLog creates
  // the directory; replay of an empty log leaves the snapshot (or nothing).
  retain_log->replay(retain_cut, [&](const Location&, const std::string& record) {
    apply_retain_record(record);
  });
}
void DurableStore::Impl::restore()
{
  auto file = journal::read_file(config.path + "/CHECKPOINT", size_t(config.max_disk_bytes / 8));
  if (!file.empty()) {
    auto body = unchecked(file);
    Decoder d(body);
    const auto magic = d.text();
    const bool subscription_options = magic == "MQTTS-CHECKPOINT-5";
    const bool gaps = subscription_options || magic == "MQTTS-CHECKPOINT-4";
    const bool embedded = gaps || magic == "MQTTS-CHECKPOINT-3";
    if ((!embedded && magic != "MQTTS-CHECKPOINT-2") || (embedded && format_version < 3) ||
        (gaps && format_version < 4) || (subscription_options && format_version < 5) ||
        d.u32() != config.partitions)
      throw std::runtime_error("checkpoint format/partition mismatch");
    checkpoint_bytes = file.size();
    next_id = d.u64();
    for (size_t p = 0; p < config.partitions; ++p) {
      message_cuts[p] = d.u64();
      state_cuts[p] = d.u64();
    }
    std::map<int64_t, std::shared_ptr<Message>> referenced;
    uint32_t count = d.u32();
    if (count > config.max_messages)
      throw std::runtime_error("checkpoint exceeds configured message limit");
    for (uint32_t i = 0; i < count; ++i) {
      int64_t id = d.u64();
      size_t partition = d.u32();
      if (partition >= messages.size() || id <= 0 || uint64_t(id) > next_id)
        throw std::runtime_error("invalid checkpoint partition/cut");
      std::shared_ptr<Message> m;
      if (embedded) {
        m = std::make_shared<Message>();
        m->id = id;
        m->partition = partition;
        m->expires = d.u64();
        m->wire = d.text();
        m->committed = true;
      } else {
        auto location = location_read(d);
        if (location.serial > message_cuts[partition])
          throw std::runtime_error("invalid checkpoint message cut");
        m = decode_message(messages[partition]->read(location), partition, location, false);
      }
      if (m->id != id || !referenced.emplace(id, m).second)
        throw std::runtime_error("checkpoint message identity mismatch");
    }
    count = d.u32();
    if (count > config.max_sessions)
      throw std::runtime_error("checkpoint exceeds configured session limit");
    for (uint32_t i = 0; i < count; ++i) {
      auto s = std::make_shared<Session>();
      s->client = d.text();
      s->owner = d.text();
      s->generation = d.u64();
      s->epoch = d.u64();
      s->expiry = d.u32();
      s->deadline = d.u64();
      s->online = d.u8();
      uint32_t next = d.u32();
      if (!next || next > 65535)
        throw std::runtime_error("invalid checkpoint packet cursor");
      s->next_packet = uint16_t(next);
      if (gaps) {
        s->overflow_sequence = d.u64();
        if (s->overflow_sequence < 0 || uint64_t(s->overflow_sequence) > next_id)
          throw std::runtime_error("invalid checkpoint overflow sequence");
      }
      uint32_t subs = d.u32();
      if (subs > config.max_subscriptions_per_session)
        throw std::runtime_error("checkpoint subscription limit");
      for (uint32_t j = 0; j < subs; ++j) {
        auto filter = d.text();
        journal::StoredSubscription sub;
        sub.qos = d.u8();
        if (sub.qos > 2)
          throw std::runtime_error("invalid stored subscription QoS");
        if (subscription_options)
          journal::read_subscription_options(d, sub);
        s->subscriptions[filter] = sub;
      }
      uint32_t entries = d.u32();
      if (entries > config.max_messages_per_session)
        throw std::runtime_error("checkpoint client backlog limit");
      for (uint32_t j = 0; j < entries; ++j) {
        int64_t id = d.u64();
        uint32_t packet = d.u32();
        auto message = referenced.find(id);
        if (message == referenced.end() || packet > 65535)
          throw std::runtime_error("invalid checkpoint delivery");
        DeliveryState entry;
        entry.message = message->second;
        entry.packet = uint16_t(packet);
        entry.attempted = entry.started = packet != 0;
        if (!s->pending.emplace(id, entry).second)
          throw std::runtime_error("duplicate checkpoint delivery");
        reference(entry.message, s);
        ++pending;
        bytes += entry.message->wire.size();
        s->bytes += entry.message->wire.size();
      }
      if (!sessions.emplace(s->client, s).second)
        throw std::runtime_error("duplicate checkpoint session");
    }
    d.end();
  }
  // Controls establish the final generation for each client. Data records carry
  // their original recipient generations; an old Clean Start can never resurrect.
  for (size_t p = 0; p < states.size(); ++p)
    states[p]->replay(state_cuts[p], [&](const Location&, const std::string& record) {
      replay_control(record, false);
    });
  expire(true);
  // Read compact ACK identities first. Replaying payloads before ACKs would
  // temporarily materialize an entire checkpoint interval of already-consumed
  // traffic in memory. Exact identities preserve holes without keeping payloads.
  for (size_t p = 0; p < states.size(); ++p)
    states[p]->replay(state_cuts[p], [&](const Location&, const std::string& record) {
      replay_control(record, true);
    });
  for (const auto& item : sessions)
    std::sort(item.second->recovery_acks.begin(), item.second->recovery_acks.end());
  for (size_t p = 0; p < messages.size(); ++p)
    messages[p]->replay(message_cuts[p],
                        [&, p](const Location& location, const std::string& record) {
                          decode_message(record, p, location, true);
                        });
  for (const auto& item : sessions) {
    std::vector<int64_t>().swap(item.second->recovery_acks);
    item.second->recovery_claims.clear();
  }
  expire(true);
  rebuild_indexes();
  restore_retained();
  validate_state();
}
void DurableStore::Impl::validate_state()
{
  check_metadata(0, pending);
  if (sessions.size() > config.max_sessions || pending > config.max_messages ||
      bytes > config.max_bytes)
    throw std::runtime_error(
        "recovered journal exceeds configured capacity; raise limits before opening");
  for (const auto& item : sessions) {
    auto s = item.second;
    if (!s->generation || !s->epoch ||
        s->subscriptions.size() > config.max_subscriptions_per_session ||
        s->pending.size() > config.max_messages_per_session ||
        s->bytes > config.max_bytes_per_session)
      throw std::runtime_error("invalid recovered session or configured capacity");
    s->packets.clear();
    for (const auto& delivery : s->pending)
      if (delivery.second.packet &&
          !s->packets.emplace(delivery.second.packet, delivery.first).second)
        throw std::runtime_error("duplicate live packet identifier in recovered session");
  }
}
void DurableStore::Impl::checkpoint()
{
  std::lock_guard<std::mutex> single(checkpoint_mutex);
  {
    std::lock_guard<std::mutex> guard(mutex);
    if (failed)
      throw std::runtime_error("failed journal cannot checkpoint");
    frozen = true;
  }
  try {
    std::vector<Ticket> fences;
    for (auto& log : messages)
      fences.push_back(log->seal());
    for (auto& log : states)
      fences.push_back(log->seal());
    if (retain_log)
      fences.push_back(retain_log->seal());
    for (const auto& fence : fences)
      if (!fence->wait())
        throw std::runtime_error(fence->error);
    struct SnapshotSession
    {
      std::string client, owner;
      uint64_t generation, epoch;
      uint32_t expiry;
      int64_t deadline;
      int64_t overflow_sequence;
      bool online;
      uint16_t next_packet;
      std::map<std::string, journal::StoredSubscription> subscriptions;
      std::vector<std::pair<std::shared_ptr<Message>, uint16_t>> pending;
    };
    uint64_t snapshot_id;
    std::vector<SnapshotSession> snapshot;
    std::vector<uint64_t> message_fences(messages.size()), state_fences(states.size());
    std::vector<std::shared_ptr<const journal::StoredRetain>> retain_snapshot;
    uint64_t retain_fence = 0;
    {
      std::lock_guard<std::mutex> guard(mutex);
      if (failed || requests)
        throw std::runtime_error("checkpoint fence failed");
      snapshot_id = next_id;
      if (retain_log)
        retain_fence = retain_log->serial();
      erase_expired_retained(DurableStore::now_ms());
      retain_snapshot.reserve(retained.size());
      for (const auto& item : retained)
        if (*item.second.committed)
          retain_snapshot.push_back(item.second.record);
      for (size_t p = 0; p < config.partitions; ++p) {
        message_fences[p] = messages[p]->serial();
        state_fences[p] = states[p]->serial();
      }
      snapshot.reserve(sessions.size());
      for (const auto& item : sessions) {
        const auto& s = *item.second;
        SnapshotSession copy{s.client,
                             s.owner,
                             s.generation,
                             s.epoch,
                             s.expiry,
                             s.deadline,
                             s.overflow_sequence,
                             s.online,
                             s.next_packet,
                             s.subscriptions,
                             {}};
        copy.pending.reserve(s.pending.size());
        for (const auto& entry : s.pending)
          copy.pending.emplace_back(entry.second.message, entry.second.packet);
        snapshot.push_back(std::move(copy));
      }
      // Writers can continue into new segments. Snapshot references pin the
      // sealed prefix until its checkpoint is durably installed.
      frozen = false;
    }
    Encoder e;
    e.text("MQTTS-CHECKPOINT-5");
    e.u32(uint32_t(config.partitions));
    e.u64(snapshot_id);
    for (size_t p = 0; p < config.partitions; ++p) {
      e.u64(message_fences[p]);
      e.u64(state_fences[p]);
    }
    std::map<int64_t, std::shared_ptr<Message>> live;
    for (const auto& s : snapshot)
      for (const auto& delivery : s.pending)
        live.emplace(delivery.first->id, delivery.first);
    e.u32(uint32_t(live.size()));
    for (const auto& item : live) {
      const auto& m = *item.second;
      if (!m.committed)
        throw std::runtime_error("uncommitted checkpoint message");
      e.u64(m.id);
      e.u32(uint32_t(m.partition));
      e.u64(m.expires);
      e.text(m.wire);
    }
    e.u32(uint32_t(snapshot.size()));
    for (const auto& s : snapshot) {
      e.text(s.client);
      e.text(s.owner);
      e.u64(s.generation);
      e.u64(s.epoch);
      e.u32(s.expiry);
      e.u64(s.deadline);
      e.u8(s.online);
      e.u32(s.next_packet);
      e.u64(s.overflow_sequence);
      e.u32(uint32_t(s.subscriptions.size()));
      for (const auto& sub : s.subscriptions)
        journal::write_subscription_record(e, sub.first, sub.second);
      e.u32(uint32_t(s.pending.size()));
      for (const auto& entry : s.pending) {
        e.u64(entry.first->id);
        e.u32(entry.second);
      }
    }
    if (e.data.size() + 4 > config.max_disk_bytes / 8)
      throw std::runtime_error("checkpoint exceeds reserved disk budget");
    journal::atomic_file(config.path + "/CHECKPOINT", checked(e.data));
    checkpoint_bytes = e.data.size() + 4;
    message_cuts = message_fences;
    state_cuts = state_fences;
    // Reclamation runs on each owning writer, serialized with new appends.
    for (size_t p = 0; p < config.partitions; ++p) {
      const size_t before = messages[p]->disk_bytes() + states[p]->disk_bytes();
      messages[p]->prune(message_fences[p], {});
      states[p]->prune(state_fences[p], {});
      LOG_INFO(
          "Durable checkpoint partition {}: before_bytes {}, message_bytes {}, "
          "session_bytes {}, checkpoint_bytes {}",
          p, before, messages[p]->disk_bytes(), states[p]->disk_bytes(), checkpoint_bytes.load());
    }
    if (retain_log) {
      Encoder retain_body;
      retain_body.text("MQTTS-RETAIN-2");
      retain_body.u64(retain_fence);
      retain_body.u32(uint32_t(retain_snapshot.size()));
      for (const auto& item : retain_snapshot) {
        retain_body.text(item->topic);
        retain_body.u8(item->qos);
        retain_body.u64(static_cast<uint64_t>(item->expires_ms));
        retain_body.text(item->payload);
        retain_body.text(item->sender);
        journal::write_retain_properties(retain_body, *item);
      }
      if (retain_body.data.size() + 4 > retain_snapshot_limit)
        throw std::runtime_error("retain snapshot exceeds reserved disk budget");
      journal::atomic_file(config.path + "/RETAIN", checked(retain_body.data));
      retain_log->prune(retain_fence, {});
      std::lock_guard<std::mutex> guard(mutex);
      retain_cut = retain_fence;
    }
  } catch (...) {
    std::lock_guard<std::mutex> guard(mutex);
    frozen = false;
    // A failed checkpoint leaves the old checkpoint and its logs usable.
    // Genuine append/flush failures are already fenced by enqueue().
    throw;
  }
}
void DurableStore::Impl::heartbeat()
{
  std::lock_guard<std::mutex> guard(mutex);
  if (frozen || failed || stopping)
    return;
  expire();
  std::vector<std::vector<std::shared_ptr<Session>>> shards(states.size());
  for (const auto& item : sessions)
    if (item.second->online && !item.second->busy)
      shards[journal::topic_hash(item.first) % states.size()].push_back(item.second);
  for (size_t p = 0; p < states.size(); ++p) {
    const auto& online = shards[p];
    for (size_t offset = 0; offset < online.size();) {
      std::vector<std::shared_ptr<Session>> live;
      size_t record_bytes = 5;
      while (offset < online.size() && live.size() < 64) {
        size_t bytes = online[offset]->client.size() + 28;
        if (record_bytes + bytes + 256 > config.max_request_bytes)
          break;
        live.push_back(online[offset++]);
        record_bytes += bytes;
      }
      if (live.empty())
        throw std::runtime_error("session identity exceeds heartbeat admission limit");
      Encoder e;
      e.u8(HEARTBEAT);
      e.u32(uint32_t(live.size()));
      std::vector<uint64_t> epochs;
      std::vector<int64_t> deadlines;
      for (const auto& s : live) {
        epochs.push_back(s->epoch);
        int64_t deadline = DurableStore::now_ms() + int64_t(s->expiry) * 1000;
        deadlines.push_back(deadline);
        e.text(s->client);
        e.u64(s->generation);
        e.u64(s->epoch);
        e.u64(deadline);
      }
      try {
        enqueue(
            *states[p], std::move(e.data),
            [=](bool ok, const Location&) {
              if (ok)
                for (size_t i = 0; i < live.size(); ++i)
                  if (live[i]->epoch == epochs[i] && live[i]->online)
                    live[i]->deadline = deadlines[i];
            },
            false);
      } catch (const Deferred&) {
        return;
      } catch (const journal::AdmissionFull&) {
        break;
      }
    }
  }
}
void DurableStore::Impl::maintain()
{
  auto last_heartbeat = std::chrono::steady_clock::now(), last_checkpoint = last_heartbeat;
  auto retry_after = last_heartbeat;
  unsigned retry_ms = 1000;
  for (;;) {
    {
      std::unique_lock<std::mutex> guard(mutex);
      if (stopped.wait_for(guard, std::chrono::milliseconds(100), [&] { return stopping; }))
        return;
    }
    try {
      auto now = std::chrono::steady_clock::now();
      if (now - last_heartbeat >= std::chrono::seconds(1)) {
        heartbeat();
        last_heartbeat = now;
      }
      bool pressure = false;
      for (const auto& log : messages)
        pressure = pressure || log->needs_checkpoint();
      for (const auto& log : states)
        pressure = pressure || log->needs_checkpoint();
      if (retain_log)
        pressure = pressure || retain_log->needs_checkpoint();
      if (now >= retry_after &&
          (now - last_checkpoint >= std::chrono::milliseconds(config.checkpoint_interval_ms) ||
           (pressure && now - last_checkpoint >= std::chrono::seconds(1)))) {
        checkpoint();
        last_checkpoint = now;
        retry_ms = 1000;
      }
    } catch (const std::exception& e) {
      LOG_ERROR("Persistent journal maintenance will retry: {}", e.what());
      retry_after = std::chrono::steady_clock::now() + std::chrono::milliseconds(retry_ms);
      retry_ms = std::min(60000U, retry_ms * 2);
    }
  }
}
void DurableStore::import_legacy(const std::string& exported)
{
  auto& v = *impl_;
  std::unique_lock<std::mutex> exclusive(v.checkpoint_mutex);
  {
    std::lock_guard<std::mutex> guard(v.mutex);
    if (v.next_id || !v.sessions.empty() || v.requests)
      throw std::runtime_error("offline import requires a new empty store");
    v.frozen = true;
    v.indexing = false;
  }
  journal::atomic_file(v.config.path + "/IMPORTING", "offline migration in progress\n");
  try {
    auto body = unchecked(exported);
    Decoder d(body);
    if (d.text() != "MQTTS-SQLITE-EXPORT-1")
      throw std::runtime_error("unsupported offline export");
    v.next_id = d.u64();
    uint32_t count = d.u32();
    if (count > v.config.max_sessions)
      throw std::runtime_error("source exceeds import session limit");
    for (uint32_t i = 0; i < count; ++i) {
      auto s = std::make_shared<Impl::Session>();
      s->client = d.text();
      s->owner = d.text();
      s->generation = d.u64();
      s->epoch = s->generation;
      s->expiry = d.u32();
      s->deadline = d.u64();
      s->online = false;
      uint32_t next = d.u32();
      if (!next || next > 65535)
        throw std::runtime_error("invalid legacy packet cursor");
      s->next_packet = uint16_t(next);
      uint32_t subs = d.u32();
      if (subs > v.config.max_subscriptions_per_session)
        throw std::runtime_error("source exceeds import subscription limit");
      for (uint32_t j = 0; j < subs; ++j) {
        auto topic = d.text();
        journal::StoredSubscription sub;
        sub.qos = d.u8();
        if (sub.qos > 2)
          throw std::runtime_error("invalid stored subscription QoS");
        // SQLite export has no option columns. Missing options stay clear.
        s->subscriptions[topic] = sub;
      }
      if (!v.sessions.emplace(s->client, s).second)
        throw std::runtime_error("duplicate legacy session");
      v.next_id = std::max(v.next_id, s->generation);
    }
    count = d.u32();
    if (count > v.config.max_messages)
      throw std::runtime_error("source exceeds import message limit");
    std::vector<Ticket> jobs;
    size_t job_bytes = 0;
    for (uint32_t i = 0; i < count; ++i) {
      int64_t id = d.u64(), expires = d.u64();
      auto topic = d.text(), wire = d.text();
      uint32_t targets = d.u32();
      Encoder e;
      e.u8(MESSAGE);
      e.u64(id);
      e.u64(expires);
      e.text(wire);
      e.u32(targets);
      for (uint32_t j = 0; j < targets; ++j) {
        auto client = d.text();
        auto generation = d.u64();
        auto packet = d.u32();
        e.text(client);
        e.u64(generation);
        e.u32(packet);
      }
      if (e.data.size() + 256 > v.config.max_request_bytes)
        throw std::runtime_error("legacy message exceeds import request limit");
      if (jobs.size() >= std::min<size_t>(64, v.config.max_requests) ||
          job_bytes + e.data.size() + 256 > v.config.max_request_bytes) {
        for (const auto& job : jobs)
          if (!job->wait())
            throw std::runtime_error(job->error);
        jobs.clear();
        job_bytes = 0;
      }
      size_t partition = journal::topic_hash(topic) % v.messages.size();
      auto m = v.decode_message(e.data, partition, Location(), true);
      m->committed = false;
      if (v.pending > v.config.max_messages || v.bytes > v.config.max_bytes)
        throw std::runtime_error("legacy backlog exceeds import capacity");
      job_bytes += e.data.size() + 256;
      jobs.push_back(
          v.messages[partition]->append(std::move(e.data), [m](bool ok, const Location& location) {
            if (ok) {
              m->location = location;
              m->committed = true;
            }
          }));
    }
    d.end();
    for (const auto& job : jobs)
      if (!job->wait())
        throw std::runtime_error(job->error);
    v.expire(true);
    v.rebuild_indexes();
    v.validate_state();
    exclusive.unlock();
    v.checkpoint();
    if (unlink((v.config.path + "/IMPORTING").c_str()) != 0)
      throw std::runtime_error("cannot finish import marker");
    int directory = open(v.config.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0)
      throw std::runtime_error("cannot open completed import directory");
    int result = fsync(directory);
    close(directory);
    if (result != 0)
      throw std::runtime_error("cannot sync completed import directory");
  } catch (...) {
    std::lock_guard<std::mutex> guard(v.mutex);
    v.fail();
    throw;
  }
}
}  // namespace mqtt
