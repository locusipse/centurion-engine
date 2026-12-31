/**
 * @file
 * @brief Defines the public extension-activity descriptor, abstract handler interface, and registry.
 *
 * This module lets an independent consumer implement a durable activity without depending on
 * `centurion.engine.activity`'s internal callback shape. A descriptor freezes a namespaced contract identity,
 * schema digests, effect class, required capabilities, and concurrency policy. A registered factory
 * produces one handler instance per attempt; the registry adapts that pairing into a
 * `centurion::engine::activity::activity_registration` consumed unmodified by the existing activity worker.
 * Registration only proves an implementation exists; a separate authorization step admits invocation,
 * and every adapted dispatch re-checks authorization, the frozen effect class, and requested capability
 * containment before a handler instance is created, so registration alone can never grant invocation
 * rights or let caller-controlled input widen an authorized grant or downgrade an effect class.
 * @see centurion.engine.activity
 * @see centurion.engine.async
 * @see centurion.engine.store
 */
export module centurion.engine.extension;

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.store;
import centurion.engine.error;
import std;

namespace centurion::engine::extension {

/** @brief Stable failure classifications for extension descriptor registration and adapted dispatch. */
export enum class error_code {
  invalid_descriptor,      /**< A descriptor is missing a required namespace, name, version, or schema digest. */
  invalid_factory,         /**< A registration is missing a factory or the factory produced no handler. */
  duplicate_descriptor,    /**< The exact descriptor is already registered under its qualified name. */
  incompatible_descriptor, /**< A different descriptor is already registered under the same qualified name. */
  unknown_extension,       /**< No descriptor is registered under the requested qualified name. */
  invalid_authorization,   /**< A requested capability grant omits a required capability or adds an unrequired one. */
};

/** @brief Classified extension registration or authorization error. */
export using error = centurion::engine::error::basic_error<error_code>;

/**
 * @brief Immutable identity, schema, effect, and concurrency contract for one registrable activity.
 *
 * Descriptor identity is the namespaced activity name plus contract version. Two registrations under the
 * same qualified name are compared field-for-field; an identical resubmission and an inconsistent one are
 * both refused, so no registration can silently change what an already-admitted contract means.
 */
export struct activity_descriptor {
  std::string              namespace_;                              /**< Owning integration namespace. */
  std::string              name_;                                   /**< Activity name, unique within the namespace. */
  std::uint32_t            contract_version_{1};                    /**< Monotonic contract version. */
  std::string              input_schema_digest_;                    /**< Canonical digest of the accepted input schema. */
  std::string              result_schema_digest_;                   /**< Canonical digest of the produced result schema. */
  bool                     result_nullable_{false};                 /**< Whether a null successful result is schema-valid. */
  store::activity_effect   effect_{store::activity_effect::unsafe}; /**< Frozen external-effect safety class. */
  std::vector<std::string> required_capabilities_;      /**< Capabilities a caller must be granted to invoke this contract. */
  std::size_t              max_concurrent_attempts_{1}; /**< Live handler-instance ceiling enforced at dispatch. */
  /** The handler publishes its intent before starting any effect; see `activity_registration`. */
  bool intent_before_effect_{false};

  /**
   * @brief Build the stable identity string used as the registry and activity-type key.
   * @return `namespace.name@version`.
   */
  [[nodiscard]] auto qualified_name() const -> std::string;

  /**
   * @brief Compare every descriptor field for exact equality.
   * @param other Descriptor compared against this one.
   * @return `true` when every field matches.
   */
  [[nodiscard]] auto operator==(const activity_descriptor& other) const -> bool = default;
};

/**
 * @brief Abstract per-attempt handler implemented by an extension.
 *
 * The registry creates one instance per dispatched attempt through the registered factory and invokes
 * `execute` at most once per instance, on the executor bound at registration. `owned_work` is a structured
 * scope the handler may use to spawn additional owned children; the registry drains that scope before the
 * handler instance is destroyed, so cancellation or shutdown never destroys a handler while its owned
 * asynchronous work remains live.
 */
export class activity_handler {
public:
  /** @brief Extension handlers are polymorphic base types. */
  virtual ~activity_handler() = default;

  /**
   * @brief Execute this attempt.
   * @param owned_work Structured scope for children owned by this attempt; drained before destruction.
   * @param context Claimed activity, fenced attempt, and cancellation token.
   * @return Durable outcome consumed by the activity worker.
   */
  virtual auto execute(async::task_scope& owned_work, activity::activity_context context)
      -> async::task<activity::execution_result> = 0;
};

/** @brief Per-attempt handler factory; invoked once for every dispatched attempt. */
export using activity_factory = std::function<std::unique_ptr<activity_handler>()>;

/**
 * @brief A Lua activity's code, as the host registers it.
 *
 * The runtime runs it: `runtime::open` binds every registered Lua activity to its runner. Each activity pins the code
 * its first attempt ran, so registering other code later changes only activities that haven't started.
 */
export struct lua_activity_source {
  std::string                           surface_{"lua-5.5-activity-v1"}; /**< The activity surface it was written for. */
  std::string                           source_;                         /**< The activity's Lua source. */
  std::vector<store::definition_module> modules_{};      /**< What it may `require`, sorted by name, each with its digest. */
  std::size_t                           memory_bytes_{}; /**< Its Lua state's ceiling per attempt; zero is the engine's. */
  std::uint64_t                         instructions_{}; /**< Its instruction ceiling per attempt; zero is the engine's. */
};

/** @brief Makes the per-attempt factory of one registered Lua activity: the runtime's runner. */
export using lua_activity_runner =
    std::function<activity_factory(const std::string& qualified_name, const lua_activity_source& source)>;

/**
 * @brief Derive the durable frozen-contract tuple persisted for one descriptor.
 *
 * The capability set is canonicalized to a sorted, de-duplicated JSON array so two spellings of the
 * same grant produce one contract identity rather than two.
 * @param descriptor Registered descriptor whose contract is being persisted or compared.
 * @return Storable contract identity.
 */
export [[nodiscard]] auto contract_identity(const activity_descriptor& descriptor) -> store::activity_contract_identity;

/** @brief Why a persisted contract cannot currently be dispatched. */
export enum class contract_availability {
  available,    /**< A registered, authorized implementation matches the recorded contract exactly. */
  unregistered, /**< No implementation is registered under the recorded qualified name. */
  incompatible, /**< An implementation is registered under that name but froze a different contract. */
  unauthorized, /**< A matching implementation is registered but has no recorded capability grant. */
};

/** @brief Inspectable finding for one persisted contract that currently blocks work. */
export struct contract_diagnostic {
  std::string           contract_id_;          /**< Persisted contract row identifier. */
  std::string           qualified_name_;       /**< Recorded `namespace.name@version`. */
  contract_availability availability_;         /**< Why the contract cannot be dispatched. */
  std::string           detail_;               /**< Redacted operator-facing explanation. */
  std::size_t           blocked_activities_{}; /**< Non-terminal activities pinned to this contract. */
  std::size_t           blocked_runs_{};       /**< Distinct runs those activities belong to. */
};

/**
 * @brief Registers extension descriptors and factories, and adapts them into the existing activity registry.
 *
 * Registration and authorization are deliberately separate steps: a registered factory proves an
 * implementation exists, but `adapt` refuses to invoke it until `authorize` has recorded an exact granted
 * capability set for that qualified name. Every adapted dispatch is bound to the executor supplied at
 * registration, re-validates the frozen effect class and requested-capability containment against the
 * authorized grant, and only then creates one handler instance from the factory.
 */
export class registry {
  struct entry {
    activity_descriptor                     descriptor_;
    activity_factory                        factory_;
    async::executor*                        executor_;
    std::optional<std::vector<std::string>> authorized_capabilities_;
    std::shared_ptr<std::atomic_size_t>     live_instances_;
    std::function<std::size_t()>            capacity_;
    std::optional<lua_activity_source>      lua_{};
  };

  mutable std::shared_mutex              _mutex;
  std::unordered_map<std::string, entry> _entries;

public:
  /** @brief Construct an empty extension registry. */
  registry() = default;

  /**
   * @brief Register one immutable descriptor and its per-attempt factory before recovery can dispatch it.
   * @param descriptor Frozen contract identity, schema digests, effect, capabilities, and concurrency policy.
   * @param factory Per-attempt handler factory.
   * @param executor Executor every adapted invocation of this contract is bound to.
   * @param capacity How many attempts the implementation can take now, or empty for always; `adapt` passes it on as
   *        the registration's `capacity_`. A proxy for remote workers uses it.
   * @return Success, or a descriptor/factory validation, duplicate, or incompatible-registration error.
   */
  auto register_extension(activity_descriptor descriptor, activity_factory factory, async::executor& executor,
                          std::function<std::size_t()> capacity = {}) -> std::expected<void, error>;

  /**
   * @brief Register a Lua activity: a contract whose implementation is Lua code over capabilities.
   *
   * It is authorized and called like any contract. Its effect class must be `idempotent`: its retries are made safe
   * call by call. It runs once a runtime opened over this registry binds it; until then a dispatch is refused.
   * @param descriptor Frozen contract identity, with the effect `idempotent`.
   * @param source Its code, which must be non-empty.
   * @return Success, or a descriptor validation, duplicate, or incompatible-registration error.
   */
  auto register_lua_activity(activity_descriptor descriptor, lua_activity_source source) -> std::expected<void, error>;

  /**
   * @brief Bind every registered Lua activity to the runtime's runner, which runs it on @p executor.
   * @param runner Makes each activity's per-attempt factory.
   * @param executor Executor every attempt of a Lua activity starts on; it outlives the bound registry's use.
   */
  auto bind_lua_activities(const lua_activity_runner& runner, async::executor& executor) -> void;

  /**
   * @brief Report how many Lua attempts may run at once: the sum of the registered Lua activities' concurrency
   * ceilings, which the registry enforces. A runtime gives each its own thread.
   * @return The sum; zero when none is registered.
   */
  [[nodiscard]] auto lua_activity_slots() const -> std::size_t;

  /**
   * @brief Record the exact capability grant authorizing invocation of a registered contract.
   *
   * The granted set must equal the descriptor's required capabilities exactly: a grant missing a required
   * capability is refused, and so is a grant that adds one the descriptor never declared, so authorization
   * itself can never widen what the frozen descriptor requires.
   *
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @param granted_capabilities Exact capability set the host grants this contract.
   * @return Success, or an unknown-extension/invalid-authorization error.
   */
  auto authorize(std::string_view qualified_name, std::vector<std::string> granted_capabilities) -> std::expected<void, error>;

  /**
   * @brief Look up a registered descriptor.
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return Descriptor copy, empty when unregistered.
   */
  [[nodiscard]] auto find_descriptor(std::string_view qualified_name) const -> std::optional<activity_descriptor>;

  /**
   * @brief Report whether a registered contract has recorded an authorized capability grant.
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return `true` only once `authorize` has succeeded for this identity.
   */
  [[nodiscard]] auto is_authorized(std::string_view qualified_name) const -> bool;

  /**
   * @brief Return the number of registered descriptors.
   * @return Registry size.
   */
  [[nodiscard]] auto size() const -> std::size_t;

  /**
   * @brief Return the number of live handler instances currently owned for one contract.
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return Live instance count, zero when unregistered.
   */
  [[nodiscard]] auto active_instances(std::string_view qualified_name) const -> std::size_t;

  /**
   * @brief Read the durable frozen-contract tuple for one registered descriptor.
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return Contract identity, empty when unregistered.
   */
  [[nodiscard]] auto contract(std::string_view qualified_name) const -> std::optional<store::activity_contract_identity>;

  /**
   * @brief Read the frozen contract of every registered contract that also has an authorized grant.
   * @return Contract identities this host may currently invoke.
   */
  [[nodiscard]] auto authorized_contracts() const -> std::vector<store::activity_contract_identity>;

  /**
   * @brief Classify one persisted contract against live registration and authorization.
   *
   * This is a pure comparison against the recorded tuple; it never registers, authorizes, claims, or
   * dispatches anything, so inspecting an unavailable contract produces no effect.
   *
   * @param recorded Contract row read back from the durable store.
   * @return Availability classification and a redacted explanation.
   */
  [[nodiscard]] auto diagnose(const store::activity_contract& recorded) const -> contract_diagnostic;

  /**
   * @brief Adapt a registered, authorized contract into an activity registration for the existing worker.
   *
   * The returned registration's handler re-checks authorization, effect equality, requested-capability
   * containment, and the concurrency ceiling on every dispatch; none of those checks are baked in once at
   * adaptation time, so a later authorization change or capacity exhaustion is honored per attempt.
   *
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return An `activity::activity_registration` ready for `activity::activity_registry::register_activity`,
   *         or an unknown-extension error.
   */
  [[nodiscard]] auto adapt(std::string qualified_name) const -> std::expected<activity::activity_registration, error>;
};

/**
 * @brief What the durable record proves about one attempt's external effect.
 *
 * Only `no_effect_admitted` permits repeating the effect, and it is trustworthy for exactly one
 * reason: no effect may start before its intent record commits, so the absence of an admitted
 * intent is a proof of absence rather than an absence of proof.
 */
export enum class effect_disposition {
  no_effect_admitted, /**< No admitted intent; the effect provably never started. */
  ambiguous_start,    /**< An intent committed and nothing was heard again; the outcome is unknown. */
  unresolved,         /**< Progress was checkpointed but no outcome is proven. */
  resolved,           /**< Terminal evidence proves what the effect did. */
};

/**
 * @brief Why a host could or could not produce a trustworthy process start token.
 *
 * The engine fixes that the token must be recorded and compared but leaves its source to the host,
 * because it is platform-specific. It also fixes what a host must do when it cannot obtain one:
 * record that fact rather than substitute a weaker one. `unsupported_platform` and `unavailable`
 * are therefore first-class outcomes, not errors to paper over -- a pid on its own is not a
 * degraded token, it is no token at all.
 */
export enum class attestation_status {
  attested,             /**< An authoritative process start marker was read for this pid. */
  unsupported_platform, /**< This build has no authoritative source for a start marker. */
  unavailable,          /**< The platform source exists but did not answer for this pid. */
};

/**
 * @brief A host's attempt to establish a process's start marker.
 *
 * `identity_` is populated only when `status_` is `attested`. There is deliberately no fallback
 * identity: publishing a pid with an invented token would let two unrelated processes compare
 * equal and be classified `owned`, which is exactly the false proof the start token exists to
 * prevent.
 */
export struct process_start_attestation {
  attestation_status                            status_{}; /**< Whether a trustworthy marker was obtained. */
  std::optional<store::effect_process_identity> identity_; /**< Complete identity, only when attested. */
  std::string                                   detail_;   /**< Redacted operator-facing reason when not attested. */
};

/**
 * @brief Read an authoritative process start marker for one live process.
 *
 * The marker is the process's own start time as the kernel reports it, which a reused pid cannot
 * reproduce: on Linux from `/proc/<pid>/stat` combined with the boot identifier, and on macOS from
 * `proc_pidinfo`'s BSD task info. Both are read through platform interfaces already available to
 * the process; no dependency is introduced. On any other platform, or when the source does not
 * answer, the result reports that rather than inventing a substitute.
 *
 * @param pid Operating-system process identifier to attest.
 * @return An attested identity, or the classified reason no trustworthy token exists.
 */
export [[nodiscard]] auto attest_process_start(std::int64_t pid) -> process_start_attestation;

/** @brief A recorded or observed process together with the operation it was started for. */
export struct process_claim {
  store::effect_process_identity identity_;      /**< Pid, start token, and process-tree ownership. */
  std::string                    operation_key_; /**< Operation the process was started for. */

  /**
   * @brief Compare identity and intended operation for exact equality.
   * @param other Claim compared against this one.
   * @return `true` when every component matches.
   */
  [[nodiscard]] auto operator==(const process_claim& other) const -> bool = default;
};

/** @brief Whether an observed process is the one an attempt started. */
export enum class process_ownership {
  owned,   /**< Every identity component and the intended operation agree. */
  reused,  /**< The pid matches but the start token does not; this is a different process. */
  foreign, /**< The observation describes a different process, tree, or operation. */
  unknown, /**< Nothing was recorded, or nothing was observed; neither proves absence. */
};

/**
 * @brief Decide whether an observed process is the one a recorded claim describes.
 *
 * A missing record and a missing observation both classify as `unknown`, never as absence: a
 * process that already exited is indistinguishable from one that never ran, and a host that died
 * before recording identity leaves the same silence as one that never spawned anything. A pid
 * match alone classifies as `reused` unless the start token also agrees.
 *
 * @param recorded Durably recorded claim, empty when identity was never published.
 * @param observed Live observation at the recorded pid, empty when nothing is there.
 * @return Ownership classification.
 */
export [[nodiscard]] auto classify_process_ownership(const std::optional<process_claim>& recorded,
                                                     const std::optional<process_claim>& observed) -> process_ownership;

/**
 * @brief Observe a live process at one pid as a comparable claim.
 *
 * The observation is produced only when the running process can itself be attested, so a pid that
 * has been recycled yields a claim carrying the *new* process's marker and classifies as `reused`
 * rather than `owned`. An exited process, or one this host cannot attest, yields no observation at
 * all, which classifies as `unknown` -- never as proof the process never ran.
 *
 * @param pid Operating-system process identifier to observe.
 * @param operation_key Operation the caller is probing on behalf of.
 * @return An observed claim, empty when nothing comparable is there.
 */
export [[nodiscard]] auto observe_process_start(std::int64_t pid, std::string operation_key) -> std::optional<process_claim>;

/**
 * @brief Value-typed read-only projection of one activity's committed effect evidence.
 *
 * The view owns its records and holds no repository, connection, or database handle, so a
 * reconciler receives durable knowledge without receiving execution-state access, and
 * reconciliation logic can be tested against constructed evidence with no database at all.
 * Records are kept ordered by publication time then identifier.
 */
export class evidence_view {
  std::string                                _activity_id;
  std::vector<store::activity_effect_record> _records;

public:
  /** @brief Construct an empty view. */
  evidence_view() = default;

  /**
   * @brief Construct a view over one activity's committed records.
   * @param activity_id Activity the records belong to.
   * @param records Committed records, in any order; retained sorted by publication time then id.
   */
  evidence_view(std::string activity_id, std::vector<store::activity_effect_record> records);

  /** @brief Activity these records belong to. @return Activity identifier. */
  [[nodiscard]] auto activity_id() const -> std::string_view;

  /** @brief All committed records. @return Records ordered by publication time then identifier. */
  [[nodiscard]] auto records() const -> std::span<const store::activity_effect_record>;

  /** @brief Whether any record was published. @return `true` when the view holds no records. */
  [[nodiscard]] auto empty() const -> bool;

  /** @brief Distinct attempts that published a record. @return Attempt identifiers in first-publication order. */
  [[nodiscard]] auto attempts() const -> std::vector<std::string>;

  /**
   * @brief Records published by one attempt.
   * @param attempt_id Publishing attempt identifier.
   * @return Ordered records, empty when that attempt published nothing.
   */
  [[nodiscard]] auto attempt_records(std::string_view attempt_id) const -> std::vector<store::activity_effect_record>;

  /**
   * @brief Look up one record by its durable identity.
   * @param attempt_id Publishing attempt identifier.
   * @param operation_key Operation key unique within that attempt.
   * @return Matching record, empty when absent.
   */
  [[nodiscard]] auto find(std::string_view attempt_id, std::string_view operation_key) const
      -> std::optional<store::activity_effect_record>;

  /**
   * @brief Classify what one attempt's records prove about its effect.
   *
   * The classification folds an admitted intent, any checkpoint, and any terminal record across the
   * attempt's records. That is sound only because the store admits at most one operation per
   * attempt; were a second operation admitted, one operation's terminal evidence could
   * classify the attempt `resolved` while another's effect stayed unaccounted for.
   *
   * @param attempt_id Attempt to classify.
   * @return Effect disposition for that attempt.
   */
  [[nodiscard]] auto disposition(std::string_view attempt_id) const -> effect_disposition;

  /**
   * @brief Classify the activity by its most blocking attempt.
   *
   * Ambiguity dominates: an attempt whose outcome is unknown is not masked by a sibling attempt
   * that resolved, because the unknown effect is still unaccounted for.
   *
   * @return Effect disposition for the activity as a whole.
   */
  [[nodiscard]] auto disposition() const -> effect_disposition;

  /**
   * @brief Process claims one attempt durably recorded.
   * @param attempt_id Attempt whose checkpoints are read.
   * @return Ordered claims, empty when identity was never published.
   */
  [[nodiscard]] auto process_claims(std::string_view attempt_id) const -> std::vector<process_claim>;

  /**
   * @brief Record whose terminal evidence the durable acceptance path may act on.
   *
   * The search runs over attempts this view classifies as `resolved`, and prefers an `admitted`
   * record over a `documentary` one. Both durable consumers require admitted proof, so returning an
   * earlier documentary record would mask genuine proof published later and park an activity that
   * in fact holds an acceptable outcome. A documentary record is returned only when no admitted one
   * exists, which is what lets a reconciler report the effect without reviving eligibility.
   *
   * The content of the returned record *is* the activity result: `accept_reconciled_outcome` stores
   * it verbatim, so anything that publishes terminal evidence publishes the bare result and never
   * an envelope around it.
   *
   * @return Proving record, empty when no outcome is proven.
   */
  [[nodiscard]] auto proven_outcome() const -> std::optional<store::activity_effect_record>;

  /**
   * @brief Runtime-owned staging these records reference and therefore retain.
   * @return Distinct staged object keys in ascending order.
   */
  [[nodiscard]] auto staged_object_keys() const -> std::vector<std::string>;
};

/** @brief What a reconciler may do given committed evidence. */
export enum class reconciliation_action {
  retry,             /**< No effect was admitted; starting it now is safe. */
  accept_completion, /**< A terminal outcome is proven; accept it once without repeating the effect. */
  await_resolution,  /**< The outcome is unknown; do not repeat the effect. */
};

/** @brief Pure reconciliation finding derived from committed evidence alone. */
export struct reconciliation_decision {
  reconciliation_action                        action_{};           /**< What the evidence permits. */
  effect_disposition                           disposition_{};      /**< Why it permits that. */
  std::optional<store::activity_effect_record> proven_outcome_;     /**< Record proving the outcome, when one exists. */
  bool                                         documentary_only_{}; /**< The proof arrived under an obsolete fence. */
  std::string                                  detail_;             /**< Redacted operator-facing explanation. */
};

/**
 * @brief Decide what committed evidence permits, without performing any effect.
 *
 * This is a pure function of a value: it reads no database, starts nothing, and never reruns the
 * original effect to discover its outcome. A `documentary_only_` finding means the proof arrived
 * under an obsolete generation — it documents that the effect happened, and it does not make the
 * run eligible again; terminal acceptance stays separately fenced.
 *
 * @param evidence Committed records for one activity.
 * @return The permitted action and the reasoning behind it.
 */
export [[nodiscard]] auto reconcile(const evidence_view& evidence) -> reconciliation_decision;

/**
 * @brief Read one activity's committed evidence into a value-typed view.
 * @param repository Durable activity repository owning effect records.
 * @param activity_id Activity whose evidence is read.
 * @return A view holding no database handle, or a classified store error.
 */
export auto load_evidence(const store::activity_repository& repository, std::string_view activity_id)
    -> std::expected<evidence_view, store::error>;

/** @brief What one pass of reconciliation concluded about a single parked activity. */
export struct reconciliation_outcome {
  std::string           activity_id_;        /**< Activity the finding describes. */
  effect_disposition    disposition_{};      /**< What its committed evidence proves. */
  reconciliation_action action_{};           /**< What that evidence permitted. */
  bool                  accepted_{};         /**< A proven outcome was accepted by this pass. */
  bool                  documentary_only_{}; /**< The proof arrived under an obsolete fence. */
  std::string           detail_;             /**< Redacted operator-facing explanation. */
};

/** @brief Summary of one reconciliation pass over parked activities. */
export struct reconciliation_summary {
  std::size_t                         inspected_{}; /**< Parked activities read. */
  std::size_t                         accepted_{};  /**< Proven outcomes accepted, once each. */
  std::size_t                         awaiting_{};  /**< Activities whose outcome remains unknown. */
  std::vector<reconciliation_outcome> outcomes_;    /**< Per-activity findings, in inspection order. */
};

/**
 * @brief Reconcile activities recovery parked, accepting only what evidence proves.
 *
 * This is the consumer side of the evidence rule in the durable runtime. For each parked activity it reads
 * committed records into a value-typed view, decides purely from that value, and then performs at
 * most one durable action: accepting a proven outcome exactly once. It never repeats an effect,
 * never probes an external system, and never fails the pass because one activity could not be
 * settled -- an activity whose fence moved under it simply stays parked and visible.
 *
 * Documentary proof is deliberately not accepted. A record published under an obsolete generation
 * documents that an effect happened; letting it drive a status change would let an expired lease
 * resurrect a cancelled run, which is the fence the cancellation generation exists to enforce.
 *
 * @param repository Durable activity repository owning parked activities and their records.
 * @param identifiers UUIDv7 source used for acceptance events.
 * @param now Acceptance time.
 * @param limit Maximum parked activities inspected in this pass.
 * @return Per-activity findings and counts, or a classified store error.
 */
export auto reconcile_recovered_activities(store::activity_repository&         repository,
                                           const std::function<std::string()>& identifiers, store::timestamp now,
                                           std::size_t limit) -> std::expected<reconciliation_summary, store::error>;

/** @brief A committed process-start checkpoint and whether its identity is attested. */
export struct published_process_start {
  store::published_effect_record record_;        /**< The committed checkpoint. */
  attestation_status             attestation_{}; /**< Whether the record carries a trustworthy identity. */
  std::string                    detail_;        /**< Redacted reason, when no identity could be attested. */

  /**
   * @brief Whether this record asserts a comparable process identity.
   * @return `true` only when a trustworthy start token was recorded.
   */
  [[nodiscard]] auto attested() const -> bool {
    return attestation_ == attestation_status::attested;
  }
};

/**
 * @brief Fenced intent, checkpoint, and evidence publication for one executing attempt.
 *
 * The publisher captures the activity, attempt, and both generations from the claim that
 * authorized the attempt, so a handler cannot publish under a fence it never held. Every call
 * returns only after a durable commit, which is what lets a handler treat a successful
 * `publish_intent` as permission to start its effect.
 */
export class evidence_publisher {
  store::activity_repository*  _repository;
  std::string                  _activity_id;
  std::string                  _attempt_id;
  std::uint64_t                _cancellation_generation{};
  std::uint64_t                _lease_generation{};
  std::function<std::string()> _identifiers;

public:
  /**
   * @brief Bind a publisher to the claim that authorized one attempt.
   * @param repository Durable activity repository that must outlive this publisher.
   * @param context Claimed activity and fenced attempt handed to the handler.
   * @param identifiers UUIDv7 source used for each newly published record.
   */
  evidence_publisher(store::activity_repository& repository, const activity::activity_context& context,
                     std::function<std::string()> identifiers);

  /**
   * @brief Commit the intent to perform one effect, before the effect starts.
   *
   * A handler must await this successfully before it starts the effect. That ordering is what
   * makes a missing intent a proof that nothing happened, and it is the only negative knowledge
   * recovery has.
   *
   * An attempt admits at most one operation: a second intent under a different key is
   * refused with `conflict`, because the per-attempt disposition could not otherwise keep a second
   * operation's ambiguity visible. Republishing the same key with identical content is an exact
   * repeat and returns the committed record.
   *
   * @param operation_key Stable key identifying this operation within the attempt.
   * @param content_json Canonical non-secret description of the intended effect.
   * @param published_at Publication time.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_intent(std::string operation_key, std::string content_json, store::timestamp published_at)
      -> std::expected<store::published_effect_record, store::error>;

  /**
   * @brief Record the identity of a process started for an admitted operation.
   * @param operation_key Stable key identifying this checkpoint within the attempt.
   * @param identity Pid, start token, and process-tree ownership evidence.
   * @param content_json Canonical non-secret checkpoint content.
   * @param published_at Publication time.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_process_identity(std::string operation_key, store::effect_process_identity identity, std::string content_json,
                                store::timestamp published_at) -> std::expected<store::published_effect_record, store::error>;

  /**
   * @brief Attest and record a process this attempt started, honestly on either outcome.
   *
   * When the host can read an authoritative start marker this publishes a complete typed identity,
   * which is what later lets recovery prove ownership. When it cannot, it publishes a checkpoint
   * that carries **no** typed identity and says so in its content. That difference is deliberate:
   * an unattested checkpoint can never be mistaken for an ownership claim, so
   * `classify_process_ownership` reports `unknown` for it instead of comparing two invented tokens
   * and concluding `owned`. Either way a checkpoint commits, so the attempt is `unresolved` rather
   * than `ambiguous_start` and recovery knows a process was started.
   *
   * @param operation_key Stable key identifying this checkpoint within the attempt.
   * @param pid Operating-system process identifier that was started.
   * @param published_at Publication time.
   * @return The committed record and how it was attested, or a classified error.
   */
  auto publish_process_start(std::string operation_key, std::int64_t pid, store::timestamp published_at)
      -> std::expected<published_process_start, store::error>;

  /**
   * @brief Record progress for an admitted operation without asserting an outcome.
   * @param operation_key Stable key identifying this checkpoint within the attempt.
   * @param content_json Canonical non-secret checkpoint content.
   * @param published_at Publication time.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_checkpoint(std::string operation_key, std::string content_json, store::timestamp published_at)
      -> std::expected<store::published_effect_record, store::error>;

  /**
   * @brief Record what an admitted effect did.
   *
   * A terminal record is what lets recovery accept an outcome instead of waiting. Published under
   * an obsolete generation this still commits, as documentary evidence of a prior effect.
   *
   * @param operation_key Stable key identifying this record within the attempt.
   * @param content_json Canonical non-secret evidence content.
   * @param terminal Whether this record proves the effect's final outcome.
   * @param staged_object_key Runtime-owned staging this evidence references and retains.
   * @param published_at Publication time.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_evidence(std::string operation_key, std::string content_json, bool terminal,
                        std::optional<std::string> staged_object_key, store::timestamp published_at)
      -> std::expected<store::published_effect_record, store::error>;
};

/**
 * @brief Record every authorized contract durably and return the rows this host can resolve.
 *
 * Recording is idempotent on the frozen tuple, so restarting a host with unchanged descriptors recovers
 * the same contract rows instead of creating new ones. The returned identifiers are what a worker's
 * claim filter and a diagnostic query both consume.
 *
 * @param source Registry whose authorized descriptors are being persisted.
 * @param repository Durable activity repository owning contract rows.
 * @param identifiers UUIDv7 source used only when a contract is recorded for the first time.
 * @param recorded_at Admission time used only on first record.
 * @return Durable contract row identifiers, or a classified store error.
 */
export auto record_contracts(const registry& source, store::activity_repository& repository,
                             const std::function<std::string()>& identifiers, store::timestamp recorded_at)
    -> std::expected<std::vector<std::string>, store::error>;

/**
 * @brief Report every persisted contract that blocks non-terminal work on this host.
 *
 * The report is produced entirely from durable rows and live registrations; no activity is claimed,
 * leased, dispatched, or failed to produce it.
 *
 * @param source Registry describing what this host implements.
 * @param repository Durable activity repository owning contract and activity rows.
 * @param resolvable_contract_ids Contract rows this host can resolve, from `record_contracts`.
 * @return Classified diagnostics ordered by contract name, or a classified store error.
 */
export auto missing_contracts(const registry& source, const store::activity_repository& repository,
                              const std::vector<std::string>& resolvable_contract_ids)
    -> std::expected<std::vector<contract_diagnostic>, store::error>;

/**
 * @brief Record every authorized contract durably and return each qualified name's persisted row id.
 *
 * Recording is idempotent on the frozen tuple, exactly as `record_contracts`; this variant keeps the
 * per-name correspondence a caller needs to pin a *new* scheduling decision to the row identifying the
 * exact contract it resolved, rather than only the flat id list `record_contracts` returns for the
 * worker's claim filter.
 *
 * @param source Registry whose authorized descriptors are being persisted.
 * @param repository Durable activity repository owning contract rows.
 * @param identifiers UUIDv7 source used only when a contract is recorded for the first time.
 * @param recorded_at Admission time used only on first record.
 * @return Qualified name to durable contract row id, or a classified store error.
 */
export auto record_contract_ids(const registry& source, store::activity_repository& repository,
                                const std::function<std::string()>& identifiers, store::timestamp recorded_at)
    -> std::expected<std::unordered_map<std::string, std::string>, store::error>;

/**
 * @brief The rows `record_contract_ids` has recorded for this registry, recording nothing.
 *
 * @param source Registry whose authorized descriptors are looked up.
 * @param repository Durable activity repository owning contract rows.
 * @return Qualified name to durable contract row id for each that was recorded, or a classified store error.
 */
export auto find_contract_ids(const registry& source, const store::activity_repository& repository)
    -> std::expected<std::unordered_map<std::string, std::string>, store::error>;

} // namespace centurion::engine::extension
