/// @file
/// @brief The daemon's remote-worker hub (ADR-0014, ADR-0028): proxy attempts waiting for a worker, the workers and
/// their open claims, and the fences that tie a worker's calls to the attempt it holds.
///
/// An internal partition: the transport's implementation units import it; consumers never see it.
///
/// A proxy handler `offer`s its attempt and waits on it. A worker's `activity.claim` binds waiting attempts to itself,
/// up to its `max`; while it has room, its open claims are capacity for the contracts it serves, so the daemon claims
/// more. A worker that completes or fails an attempt resolves it, and the proxy returns that result to the in-process
/// worker, which settles it. A worker that disconnects or stops heartbeating loses what it holds: the proxy returns
/// `abandoned`, and recovery decides by the effect class.
module centurion.engine.transport:hub;

import std;
import centurion.engine.activity;
import centurion.engine.extension;
import centurion.engine.store;

/// @cond internal
namespace centurion::engine::transport::detail {

using clock = std::chrono::steady_clock;

// The identity a worker's calls carry: the attempt as it was claimed.
struct fence {
  std::string   activity_id_;
  std::string   attempt_id_;
  std::uint64_t lease_generation_{};

  auto operator==(fence const&) const -> bool = default;
};

// One attempt a proxy handler waits on.
struct attempt {
  std::string                               contract_;
  activity::activity_context                context_;
  fence                                     fence_;
  std::uint64_t                             holder_{};   // the session holding it; 0 while no worker has it
  clock::time_point                         deadline_{}; // the holder must heartbeat by then
  std::optional<activity::execution_result> result_{};
  bool                                      lost_{};    // its holder went away or went silent
  bool                                      stopped_{}; // run control stopped it
  bool                                      done_{};    // the proxy has returned

  // Re-armed before each check, so a wake between the check and the wait still ends the wait.
  std::mutex                        wake_mutex_;
  std::shared_ptr<std::stop_source> wake_source_{std::make_shared<std::stop_source>()};

  auto arm() -> std::stop_token {
    auto const lock = std::scoped_lock{wake_mutex_};
    wake_source_    = std::make_shared<std::stop_source>();
    return wake_source_->get_token();
  }

  auto wake() -> void {
    auto current = std::shared_ptr<std::stop_source>{};
    {
      auto const lock = std::scoped_lock{wake_mutex_};
      current         = wake_source_;
    }
    current->request_stop();
  }
};

// A worker's `activity.claim` that hasn't been answered.
struct claim_wait {
  std::uint64_t                         session_{};
  std::uint64_t                         request_{};
  std::size_t                           max_{};
  clock::time_point                     deadline_{};
  std::vector<std::shared_ptr<attempt>> bound_{};
};

// A claim to answer now: the attempts bound to it, possibly none when it waited out its time.
struct ready_claim {
  std::uint64_t                         session_{};
  std::uint64_t                         request_{};
  std::vector<std::shared_ptr<attempt>> attempts_{};
};

// Why a worker call is refused.
enum class refusal {
  invalid, // not registered, an unknown contract, registered twice
  fenced,  // the attempt isn't this worker's current one
};

// What a heartbeat tells the worker.
struct heartbeat_answer {
  bool stop_{};
};

// What the proxy should do now.
struct proxy_step {
  std::optional<activity::execution_result> outcome_{};
  clock::duration                           wait_{};
};

class hub {
  struct worker {
    std::string              name_;
    std::vector<std::string> contracts_;
  };

  mutable std::mutex                                           _mutex;
  std::vector<extension::activity_descriptor>                  _descriptors;
  std::chrono::milliseconds                                    _lease;
  std::map<std::uint64_t, worker>                              _workers; // by session
  std::vector<claim_wait>                                      _waits;
  std::deque<std::shared_ptr<attempt>>                         _unbound;
  std::map<std::string, std::shared_ptr<attempt>, std::less<>> _live; // by activity id, every attempt not yet returned
  std::deque<ready_claim>                                      _ready;
  // Settled fences and the digest of what settled them, so an identical retry after a lost response is acknowledged.
  std::deque<std::pair<std::string, std::string>> _recent;
  std::function<void()>                           _on_ready;    // wakes the server to answer ready claims
  std::function<void()>                           _on_capacity; // wakes the scheduler: a worker has room now

  static constexpr std::size_t recent_limit = 1024;

  static auto key(fence const& of) -> std::string {
    return std::format("{}/{}/{}", of.activity_id_, of.attempt_id_, of.lease_generation_);
  }

  auto serves(worker const& who, std::string_view contract) const -> bool {
    return std::ranges::contains(who.contracts_, contract);
  }

  // Gives @p offered to the oldest open claim of a worker that serves it. Called with the lock held.
  auto bind(std::shared_ptr<attempt> const& offered) -> bool {
    for (auto wait = _waits.begin(); wait != _waits.end(); ++wait) {
      auto const found = _workers.find(wait->session_);
      if (found == _workers.end() || !serves(found->second, offered->contract_)) {
        continue;
      }
      hand_out(offered, wait->session_);
      wait->bound_.push_back(offered);
      // Answer at once: a long poll returns as soon as it has work.
      _ready.push_back(ready_claim{.session_ = wait->session_, .request_ = wait->request_, .attempts_ = std::move(wait->bound_)});
      _waits.erase(wait);
      return true;
    }
    return false;
  }

  auto hand_out(std::shared_ptr<attempt> const& offered, std::uint64_t session) -> void {
    offered->holder_   = session;
    offered->deadline_ = clock::now() + _lease;
  }

  // Called with the lock held, so `connect({}, {})` as the server stops leaves no callback running into it.
  static auto notify(std::function<void()> const& callback) -> void {
    if (callback) {
      callback();
    }
  }

public:
  hub(std::vector<extension::activity_descriptor> descriptors, std::chrono::milliseconds lease)
      : _descriptors(std::move(descriptors)), _lease(lease) {
  }

  [[nodiscard]] auto descriptors() const -> std::vector<extension::activity_descriptor> const& {
    return _descriptors;
  }

  [[nodiscard]] auto lease() const -> std::chrono::milliseconds {
    return _lease;
  }

  [[nodiscard]] auto knows(std::string_view contract) const -> bool {
    return std::ranges::any_of(_descriptors, [&](auto const& descriptor) { return descriptor.qualified_name() == contract; });
  }

  // The server's callbacks, or empty ones when it stops.
  auto connect(std::function<void()> on_ready, std::function<void()> on_capacity) -> void {
    auto const lock = std::scoped_lock{_mutex};
    _on_ready       = std::move(on_ready);
    _on_capacity    = std::move(on_capacity);
  }

  // ---------------------------------------------------------------------------
  // the proxies' side

  // How many attempts of @p contract the daemon may hold: those it holds, and what open claims ask for.
  [[nodiscard]] auto capacity(std::string_view contract) const -> std::size_t {
    auto const lock  = std::scoped_lock{_mutex};
    auto       total = std::size_t{0};
    for (auto const& [id, live] : _live) {
      total += live->contract_ == contract ? 1U : 0U;
    }
    for (auto const& wait : _waits) {
      if (auto found = _workers.find(wait.session_); found != _workers.end() && serves(found->second, contract)) {
        total += wait.max_ - wait.bound_.size();
      }
    }
    return total;
  }

  auto offer(std::string contract, activity::activity_context context) -> std::shared_ptr<attempt> {
    auto offered       = std::make_shared<attempt>();
    offered->contract_ = std::move(contract);
    offered->fence_    = fence{.activity_id_      = context.claim_.activity_.id_,
                               .attempt_id_       = context.claim_.attempt_.id_,
                               .lease_generation_ = context.claim_.activity_.lease_generation_};
    offered->context_  = std::move(context);
    auto const lock    = std::scoped_lock{_mutex};
    _live.insert_or_assign(offered->fence_.activity_id_, offered);
    if (bind(offered)) {
      notify(_on_ready);
    } else {
      _unbound.push_back(offered);
    }
    return offered;
  }

  // Decides what the proxy of @p waiting does next: return an outcome, or wait (at most until the next deadline).
  auto step(std::shared_ptr<attempt> const& waiting, bool cancelled) -> proxy_step {
    auto const lock = std::scoped_lock{_mutex};
    auto const now  = clock::now();
    auto const end  = [&](activity::execution_result outcome) {
      waiting->done_ = true;
      _live.erase(waiting->fence_.activity_id_);
      std::erase(_unbound, waiting);
      return proxy_step{.outcome_ = std::move(outcome), .wait_ = {}};
    };
    if (waiting->result_) {
      return end(std::move(*waiting->result_));
    }
    if (cancelled) {
      // Run control stopped the attempt. The in-process worker discards this result; the holder hears `stop` on its
      // next heartbeat, and anything it sends after is fenced.
      waiting->stopped_ = true;
      if (waiting->holder_ != 0) {
        _recent.emplace_back("stop:" + key(waiting->fence_), std::to_string(waiting->holder_));
        if (_recent.size() > recent_limit) {
          _recent.pop_front();
        }
      }
      return end(activity::execution_result{.status_        = activity::execution_status::failed,
                                            .result_json_   = std::nullopt,
                                            .error_class_   = "cancelled",
                                            .error_message_ = "run control stopped the attempt",
                                            .error_json_    = R"json({"code":"cancelled","retryable":false})json",
                                            .retry_after_   = std::nullopt});
    }
    // Not yet handed to a worker: it never left the daemon, so it waits for the next claim. Giving it up would make
    // recovery treat an effect that never started as ambiguous.
    if (waiting->holder_ == 0 && !waiting->lost_) {
      return proxy_step{.outcome_ = std::nullopt, .wait_ = std::chrono::hours{1}};
    }
    // Held by a worker that went away or stopped heartbeating.
    auto const deadline = waiting->deadline_;
    if (waiting->lost_ || now >= deadline) {
      waiting->lost_ = true;
      return end(activity::execution_result{.status_        = activity::execution_status::abandoned,
                                            .result_json_   = std::nullopt,
                                            .error_class_   = {},
                                            .error_message_ = {},
                                            .error_json_    = std::nullopt,
                                            .retry_after_   = std::nullopt});
    }
    return proxy_step{.outcome_ = std::nullopt, .wait_ = deadline - now};
  }

  // ---------------------------------------------------------------------------
  // the workers' side, on the server's I/O thread

  auto register_worker(std::uint64_t session, std::string name, std::vector<std::string> contracts)
      -> std::expected<void, std::string> {
    auto const lock = std::scoped_lock{_mutex};
    if (_workers.contains(session)) {
      return std::unexpected(std::string{"this connection already registered"});
    }
    if (contracts.empty()) {
      return std::unexpected(std::string{"a worker serves at least one contract"});
    }
    for (auto const& contract : contracts) {
      if (!knows(contract)) {
        return std::unexpected(std::format("contract {} isn't one this daemon accepts from workers", contract));
      }
    }
    _workers.emplace(session, worker{.name_ = std::move(name), .contracts_ = std::move(contracts)});
    return {};
  }

  [[nodiscard]] auto registered(std::uint64_t session) const -> bool {
    auto const lock = std::scoped_lock{_mutex};
    return _workers.contains(session);
  }

  // Opens a claim: binds what is waiting at once (answering now if anything was), else waits until @p wait passes.
  auto claim(std::uint64_t session, std::uint64_t request, std::size_t max, std::chrono::milliseconds wait)
      -> std::optional<ready_claim> {
    auto answer = std::optional<ready_claim>{};
    {
      auto const lock  = std::scoped_lock{_mutex};
      auto const found = _workers.find(session);
      auto       taken = std::vector<std::shared_ptr<attempt>>{};
      for (auto offered = _unbound.begin(); offered != _unbound.end() && taken.size() < max;) {
        if (serves(found->second, (*offered)->contract_)) {
          hand_out(*offered, session);
          taken.push_back(*offered);
          offered = _unbound.erase(offered);
        } else {
          ++offered;
        }
      }
      if (!taken.empty() || wait <= std::chrono::milliseconds::zero()) {
        answer = ready_claim{.session_ = session, .request_ = request, .attempts_ = std::move(taken)};
      } else {
        _waits.push_back(claim_wait{.session_ = session, .request_ = request, .max_ = max, .deadline_ = clock::now() + wait});
        notify(_on_capacity); // the daemon may claim for this worker now
      }
    }
    return answer;
  }

  // Claims waiting for work with nothing bound yet: a worker that waits is an idle connection (ADR-0026).
  [[nodiscard]] auto waiting_claims() const -> std::size_t {
    auto const lock = std::scoped_lock{_mutex};
    return static_cast<std::size_t>(std::ranges::count_if(_waits, [](claim_wait const& wait) { return wait.bound_.empty(); }));
  }

  // Claims answered by an offer since the last call.
  auto take_ready() -> std::deque<ready_claim> {
    auto const lock  = std::scoped_lock{_mutex};
    auto       taken = std::deque<ready_claim>{};
    taken.swap(_ready);
    return taken;
  }

  // Claims whose wait passed, answered empty; and when the next one passes.
  auto expire(clock::time_point now) -> std::pair<std::vector<ready_claim>, std::optional<clock::time_point>> {
    auto const lock    = std::scoped_lock{_mutex};
    auto       expired = std::vector<ready_claim>{};
    auto       next    = std::optional<clock::time_point>{};
    std::erase_if(_waits, [&](claim_wait& wait) {
      if (wait.deadline_ <= now) {
        expired.push_back(ready_claim{.session_ = wait.session_, .request_ = wait.request_, .attempts_ = std::move(wait.bound_)});
        return true;
      }
      next = next ? std::min(*next, wait.deadline_) : wait.deadline_;
      return false;
    });
    return {std::move(expired), next};
  }

  // The attempt @p session holds under @p of, for evidence.
  [[nodiscard]] auto held(std::uint64_t session, fence const& of) const -> std::expected<std::shared_ptr<attempt>, refusal> {
    auto const lock  = std::scoped_lock{_mutex};
    auto const found = _live.find(of.activity_id_);
    if (found == _live.end() || found->second->holder_ != session || found->second->fence_ != of || found->second->done_) {
      return std::unexpected(refusal::fenced);
    }
    return found->second;
  }

  auto heartbeat(std::uint64_t session, fence const& of) -> std::expected<heartbeat_answer, refusal> {
    auto const lock  = std::scoped_lock{_mutex};
    auto const found = _live.find(of.activity_id_);
    if (found == _live.end() || found->second->holder_ != session || found->second->fence_ != of) {
      // A stopped attempt's holder hears `stop` until it lets go; any other unknown fence is lost.
      auto const stopped = std::ranges::find_if(_recent, [&](auto const& entry) { return entry.first == "stop:" + key(of); });
      if (stopped != _recent.end() && stopped->second == std::to_string(session)) {
        return heartbeat_answer{.stop_ = true};
      }
      return std::unexpected(refusal::fenced);
    }
    auto& held     = *found->second;
    held.deadline_ = clock::now() + _lease;
    held.wake(); // the proxy waits on the deadline: let it see the new one
    return heartbeat_answer{.stop_ = held.context_.cancellation_.stop_requested()};
  }

  // Settles what @p session holds under @p of with @p outcome. An identical repeat of a settlement is acknowledged.
  auto settle(std::uint64_t session, fence const& of, activity::execution_result outcome, std::string const& digest)
      -> std::expected<bool, refusal> {
    auto waking = std::shared_ptr<attempt>{};
    {
      auto const lock  = std::scoped_lock{_mutex};
      auto const found = _live.find(of.activity_id_);
      if (found == _live.end() || found->second->holder_ != session || found->second->fence_ != of || found->second->done_ ||
          found->second->result_ || found->second->stopped_) {
        auto const settled = std::ranges::find_if(_recent, [&](auto const& entry) { return entry.first == key(of); });
        if (settled != _recent.end() && settled->second == std::format("{}:{}", session, digest)) {
          return true;
        }
        return std::unexpected(refusal::fenced);
      }
      found->second->result_ = std::move(outcome);
      _recent.emplace_back(key(of), std::format("{}:{}", session, digest));
      if (_recent.size() > recent_limit) {
        _recent.pop_front();
      }
      waking = found->second;
    }
    waking->wake();
    return false;
  }

  // A worker's connection closed: what it was sent is lost, what it was never sent waits for another worker, and its
  // claims are gone.
  auto disconnect(std::uint64_t session) -> void {
    auto lost = std::vector<std::shared_ptr<attempt>>{};
    {
      auto const lock = std::scoped_lock{_mutex};
      _workers.erase(session);
      std::erase_if(_waits, [&](claim_wait const& wait) { return wait.session_ == session; });
      auto unsent = std::vector<std::shared_ptr<attempt>>{};
      std::erase_if(_ready, [&](ready_claim& ready) {
        if (ready.session_ != session) {
          return false;
        }
        unsent.insert(unsent.end(), ready.attempts_.begin(), ready.attempts_.end());
        return true;
      });
      auto rebound = false;
      for (auto& again : unsent) {
        again->holder_ = 0;
        if (bind(again)) {
          rebound = true;
        } else {
          _unbound.push_back(std::move(again));
        }
      }
      if (rebound) {
        notify(_on_ready);
      }
      for (auto const& [id, live] : _live) {
        if (live->holder_ == session) {
          lost.push_back(live);
        }
      }
      for (auto const& gone : lost) {
        gone->lost_ = true;
      }
    }
    for (auto const& gone : lost) {
      gone->wake();
    }
  }
};

} // namespace centurion::engine::transport::detail
/// @endcond
