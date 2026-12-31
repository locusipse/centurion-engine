# The `centurion-workflow` CLI

`centurion-workflow` runs the engine in-process against one SQLite file. A
command that needs workflows to make progress (`--wait`) runs the engine's
scheduler itself, and every other command reads or writes the store and exits.
`serve` is the engine daemon: it owns the database and
serves the [protocol](protocol.md) on a socket. While a daemon serves the
database, starts, answers, signals and run control go through it ([client
mode](#client-mode)); `--daemon auto` starts one on demand when none does.
Every other command still reads or writes the file, which is safe at any
time because the database is in WAL mode.

The binary lives in `src/cmds/centurion-workflow/` ([layout](#layout)). Its
command line is an [etcli-cpp](https://github.com/locusipse/etcli-cpp) tree
([help and errors](#help-and-errors)). It drives `centurion.engine.runtime`
([source layout](../README.md#source-layout)). This page is the reference for
the CLI and for the Lua host surfaces the engine serves.

## Global options

| Option | Default | Meaning |
|---|---|---|
| `--database PATH` | `$CENTURION_WORKFLOW_DATABASE`, else `centurion-workflow.db` | the SQLite file; it is migrated whenever a runtime opens it, except [under another process's daemon](#updating-under-a-running-daemon) |
| `--principal NAME` | `local` | who is acting: the bundle authorization and run-owner identity |
| `--json` | off | machine-readable output (one JSON document, or JSON lines for `run history`) |
| `--daemon MODE` | `join` | how a command reaches the daemon: `never`, `join` or `auto` ([client mode](#client-mode)); anything else exits 2 |
| `--daemon-wait DURATION` | `10s` | how long to wait for a daemon to answer `hello`: one starting on demand, or one that holds the lock but isn't listening yet (such as `500ms`, `10s` or `1m`; a bare number is seconds; anything else exits 2) |

Every command inherits the global options, before or after its words. Each
option is declared with a kind, and a value of another kind is a parse error
(exit 2, [below](#help-and-errors)): `--database` and the other paths are
paths, `--daemon` and `interaction list --status` choose among their words,
`--daemon-wait`, `serve --idle-exit` are durations, the `--timeout`s and
`serve --max-frame-bytes` are unsigned integers, and a text option such as
`--key` or `--effects` may not be given empty.

## Commands

| Command | What it does |
|---|---|
| `db migrate` | apply pending engine migrations |
| `db status` | list the engine migrations and whether each one is applied |
| `bundle install <dir>` | install and publish one bundle directory, or every bundle directory directly under `<dir>` |
| `bundle list` | the bundles the principal may start; the published version is marked |
| `bundle publish <name@ver>` / `bundle retire <name@ver>` | choose the version a bare-name start selects, or stop admitting new runs of a version |
| `script check <file> [--input JSON] [--engine-version V] [--modules DIR]` | evaluate the script once against an empty history and store nothing: what a new run's first step would decide, including syntax and runtime errors |
| `script run <file> [--input JSON] [--engine-version V] [--modules DIR] [--grants JSON] [--effects JSON] [--wait] [--timeout S] [--local]` | install the script as a `generated` definition named `script:<stem>` and start a run of it, owned by the principal; through the daemon when one serves the database ([client mode](#client-mode)). `--modules` freezes every other `.lua` file under `DIR` as one of its [modules](#lua-modules), on `lua-5.5-v10` and later. `--grants` gives the run its [capability grants](#capabilities-and-grants) |
| `definition modules <id> [--source NAME]` | the [modules](#lua-modules) a definition froze, each with its digest, or with `--source` one module's stored source |
| `run start <name[@ver]> [--input JSON] [--key K] [--effects JSON] [--wait] [--timeout S] [--local]` | start a bundle run: the published version, or the version named; through the daemon when one serves the database. `--effects` sets what its [effect log](#the-effect-log) records |
| `run list [--all]` | the runs the principal owns that aren't finished, or all the runs it owns, newest first; other principals' runs never appear. An operator who wants every run reads the file with `run export` or SQL |
| `run show <id>` | one run: status, result, error, its [grants](#capabilities-and-grants), and its pending activities, marked by whether this binary serves them |
| `run history <id>` | the run's event history |
| `run effects <id> [--activity ID]` | the run's capability calls from its [effect log](#the-effect-log), oldest first: each with its activity and position, capability, version and implementation, state, rule and timing, and its recorded input, output or failure; `--json` gives them as the protocol's `run.effects` does |
| `run prune-effects` | drop the payloads each run's retention allows, and say how many calls lost them |
| `run pause` / `run resume` / `run cancel <id> [--lineage REF] [--key K]`; `run cancel` also `[--reason TEXT]` | durable run control, authorized against the run's owners; through the daemon when one serves the database. `--reason` is the reason recorded with the control, "cancel requested from the command line" when not given |
| `run signal <id> <name> [--payload JSON] [--lineage REF] [--key K]` | send a signal to the run's inbox, authorized against the run's owners and idempotent by key; prints the signal, its ordinal, and whether it was `delivered` to a waiting receive or `queued`; through the daemon when one serves the database |
| `interaction list [--status S] [--lineage REF]` | the interactions (`workflow.interact`) of runs the principal owns, oldest first: `pending` by default, or `answered`, `expired` or `cancelled`; each with its prompt and what it takes. The question of a [held start](#held-starts) takes no answer here: `--json` marks it `held_start` |
| `interaction answer <id> <answer> [--lineage REF] [--key K]` | answer one: `approve` or `reject`, one of a choice's options, or any text for a question. An answer it doesn't take exits with the usage code. A run waiting on it becomes runnable, and continues at the next scheduler pass. Through the daemon when one serves the database |
| `pool list` | each [pool of slots](#pools) of the database: its capacity, who holds its slots and who waits, since when; `--json` gives it as the protocol's [`pool.list`](protocol.md#poollist) does |
| `run replay <id> [--source FILE]` | re-evaluate the run against its frozen source, or against `FILE`, and report any divergence; read-only |
| `run export <id>` | JSON lines: the run, its definition and source, every event, every activity, and every interaction |
| `serve [--socket PATH] [--max-frame-bytes N] [--remote-contracts FILE] [--idle-exit COOLDOWN]` | the engine daemon: take the daemon lock (`<database>.serve.lock`; a second `serve` on the same file exits 1 with `conflict: database is served by pid N`), recover, run workflows, and serve the [protocol](protocol.md) on an owner-only socket (`<database>.sock` by default, at most 103 bytes) until interrupted (SIGINT or SIGTERM), stopped by a client's [`daemon.stop`](protocol.md#daemonstop), or, with `--idle-exit`, idle for the whole cooldown (such as `0`, `500ms`, `60s` or `5m`; a bare number is seconds; anything else exits 2) with no client [holding](protocol.md#daemonhold-and-daemonrelease) it. Without it the daemon is long-running. Stopping or [retiring](protocol.md#retiring) removes the socket, ends open streams with `shutdown`, answers new requests `unavailable` (`retiring`), drains the scheduler for at most 10 seconds, and exits: 0, or 1 when work still running at that deadline was abandoned to recovery. `--remote-contracts` names a JSON file of the activity contracts [remote workers](protocol.md#remote-workers) may serve: `{"schema_version": 1, "contracts": [{"namespace", "name", "version", "input_schema_digest", "result_schema_digest", "effect"}]}`, where each schema digest is a SHA-256 in 64 lowercase hexadecimal digits, each optionally with `result_nullable`, `max_concurrent_attempts` (default 1), `capabilities` (the capability names the contract requires, each a grant a run must hold) and `intent_before_effect`; an unknown field or a bad value exits 2 |
| `serve status` | the daemon serving the database: pid, server, mode and cooldown, uptime, why it is still up (`daemon.status`'s [`reason`](protocol.md#daemonstatus)) and its holds; `--json` gives `{"served": true, "daemon": <daemon.status>}`. With no daemon it prints `no daemon serves <database>` (`{"served": false}`) and exits 0 |
| `serve stop [--timeout S]` | send [`daemon.stop`](protocol.md#daemonstop) to the daemon serving the database, held or busy, wait up to `S` seconds (default 30) for it to exit, and print `stopped pid N`. With no daemon it prints `no daemon serves <database>` and exits 0; one still stopping at the deadline exits 1 |

### Bundles

A bundle is a directory holding `bundle.json` and a Lua entry file. The
manifest is a closed schema, so an unknown key is refused rather than
ignored:

```json
{
  "schema_version": 2,
  "name": "greet",
  "version": 1,
  "entry": "main.lua",
  "lua_version": "5.5",
  "engine_version": "lua-5.5-v2",
  "input_contract": {
    "schema_version": 1,
    "additional_properties": false,
    "required": { "who": "string" }
  },
  "authorized_principals": ["local"],
  "purpose": "Greets a person by name.",
  "requires": [],
  "output_contract": { "required": { "greeting": "string" } },
  "needs": [{ "capability": "clock" }],
  "pools": {},
  "options": { "times": { "default": 1, "min": 1, "max": 3 } },
  "steps": [],
  "gates": [],
  "children": [],
  "effects": { "writes": [], "never": [] },
  "slots": []
}
```

Every field but `authorized_principals` and
[`activities`](#activities-of-a-bundles-own) is required, and may be empty (`[]`
or `{}`). A missing one is named.

| Field | Holds | What the engine does with it |
|---|---|---|
| `schema_version` | 2 | the manifest's form; see [the earlier form](#the-earlier-form) |
| `name`, `version`, `entry`, `lua_version`, `engine_version` | the bundle, its version, its Lua entry, the Lua version and the [host surface](#host-surfaces) | installs the definition |
| `input_contract` | a [contract](#contracts) | checks a start's input |
| `authorized_principals` | who may start it; without them, nobody | checks a start |
| `purpose` | 1 to 500 characters: what the workflow does | keeps it |
| `requires` | texts: what must be true before it starts | keeps them |
| `output_contract` | a [contract](#contracts), which may give `states` | checks the result a run completes with |
| `needs` | `{"capability", "limits"}` entries, whose limits may hold [blanks](#blanks) | requests these [capability grants](#capabilities-and-grants) for every run started through the bundle |
| `pools` | the most each step may take of each [pool](#pools), such as `{"build": 2}` | checks each activity call |
| `options` | settings, each with a default and bounds | [checks and fills them](#options) at a start |
| `steps` | `{"id", "kind"}` entries with unique ids, and optionally `repeats`, `gate` and `bundle` | checks the form; what a kind means is the host's and the author's |
| `gates` | `{"name", "kind", "shows"}` entries with unique names, and optionally `repeats` | checks the form |
| `children` | `name@version` references: the bundles its runs start | [refuses a child](#children-of-a-bundle) that is not listed |
| `effects` | `{"writes": [text], "never": [text]}` | keeps them |
| `slots` | `{"name", "input", "output"}` entries with unique names: places a project's own code can fill | from `lua-5.5-v13`, checks that `input` and `output` are [contracts](#contracts), and holds [a call of the slot](#slots) to them |
| `activities` (optional) | `{"name", "module", "surface"}` entries: files of the bundle that are [Lua activities](#activities-of-a-bundles-own) | runs the file when the bundle's workflow calls the name, in a host that allows it |

The entry has to stay inside the bundle directory. Installing is idempotent
over the whole frozen tuple: the source and the manifest. A
changed bundle under an installed `name@version` is refused, which catches
"edited the Lua but forgot to bump the version". Any edit of the manifest needs
a new version, reordered keys included. A bundle without its manifest is not
installed. The stored manifest is what [`bundle.get`](protocol.md#bundleget)
returns. A host that installs a bundle under another name stores the manifest
as written, so its `name` stays the author's, and its `children` has to hold
the names the children are installed under.

#### Content digest

A bundle's content digest is SHA-256 over its stored manifest (the manifest
without white space), its entry file and its other Lua files with their module
names, each preceded by its length. It leaves out the host's modules and the
name the bundle is installed under, so a new host, and a host that renames a
bundle, do not change it. A folder and the bundle installed from it have the
same digest: `runtime::read_bundle` gives it for a folder
(`bundle_manifest::content_sha256_`), `runtime::read_installed_content` for an
installed `name@version` with its children, and the
[start check](#what-the-start-check-is-told) is told the same values.
`bundle list --json` and `bundle install --json` print it as `content_sha256`,
and so do [`bundle.list` and `bundle.get`](protocol.md#bundlelist).

A host whose own modules changed may install an unchanged bundle again. The
installed bundle stays as it was, with the modules of the host that first
installed it, so nothing changes under its runs, and its new runs use that copy
too; only a new version takes the new modules. `bundle install` says so, in its
plain output and with `kept_host_modules` in JSON. A start also
[tells the host](#what-the-start-check-is-told) of an installed bundle that
lacks one of the host's modules, or holds another under that name, since its
runs may fail for it.

A bundle installed by an earlier engine did not keep the digest. When it has
modules, nothing says which were the host's, so its digest is unknown (empty in
C++, `null` in JSON), and it is installed again only with identical modules. A
new version has a digest. A stored value that is not 64 lowercase hexadecimal
characters reads as unknown too. An earlier engine refuses to install again a bundle
that this one installed, under the same version.

#### Contracts

A contract is `{"required": {…}}`. Each required field has a type (`null`,
`number`, `string`, `boolean`, `object`, `array` or `any`), or is
`{"type": "object", "fields": <contract>}` for an object with a shape of its
own. `additional_properties: false` refuses fields that `required` does not
name. In Lua an empty table encodes as `{}`, so a list that may be empty has
to be made with `json.array` (`lua-5.5-v5` and later) to pass as an `array`.
The input contract has to give `schema_version` 1 and
`additional_properties`; the output contract and nested ones may leave both
out, and then admit other fields. A contract of an output may give `states`:
the values its required string field `state` may have.

```json
{
  "required": {
    "report": {
      "type": "object",
      "fields": { "required": { "state": "string" }, "states": ["done", "waiting"] }
    }
  }
}
```

A start checks the input against the input contract, and a refused one is
`invalid_argument`. When a run would complete, its result, the JSON the
script passes to `workflow.complete`, has to be an object that meets the
output contract. Otherwise the run fails with `output_contract` and a
message that names the field. `run replay` reaches the same verdict.

#### Options

An option is `{"default", "min", "max"}` for a number, `{"default",
"values"}` for a text, or `{"default"}` for a boolean. A start gives the ones
it sets in the member `options` of its input, so no input contract may
declare a field of that name. A value of the wrong type or out of bounds, or
a name the manifest does not declare, refuses the start with
`invalid_argument`. When the manifest declares any option, the run's input
holds every one of them under `options`, with the defaults filled in; the
script reads them from `workflow.input()`. A request key still compares the
input as it was sent.

#### Blanks

In the `limits` of an entry of `needs`, `{"from_input": "<field>"}` stands for
a value that each start takes from its input, a string or a list of strings:

```json
{ "capability": "files.read", "limits": { "root": { "from_input": "work" }, "also": [{ "from_input": "cache" }] } }
```

A blank is an object with that one member, anywhere inside `limits`, also in
an array, but not in place of `limits`. The field it names has to be in
`input_contract.required` with the type `string` or `array`; anything else is
refused when the bundle is installed. A list is put where the blank is, so a
blank that names an `array` can't be an item of an array. At a start the list
has to hold 1 to 64 strings, each of 1 to 4096 bytes, or the start is
`invalid_argument`. A start fills the blanks from the checked input, before
the host's grant policy sees the grants, and the run holds the filled values: a
capability never sees a blank. The stored manifest, and so
[`bundle.get`](protocol.md#bundleget), keeps the blanks. The engine does not
judge the value: whoever starts the run chooses it, so a host that bounds what
may be granted does that in its grant policy.

#### Children of a bundle

A run of a bundle starts, with `workflow.child`, `workflow.children` or
`workflow.start`, only bundles its manifest's `children` names, by
`name@version`. A bare name in the script means the version `children` lists,
whatever is published. When it lists more than one, the script has to name the
version, and a bare name is refused with `child_ambiguous`. A bundle that is
not listed is refused with `child_not_listed`. A child's options
are checked and filled as a start's are.

A child holds its parent's grants, or the part of them the command names, and
never its own `needs` in addition. A child whose `needs` name a capability that
it would not hold is refused at its start with `child_needs`. Only the names are
compared, not the limits, and a child's blanks are not filled: it holds its
parent's values. A child whose `needs` are empty holds what it is given. A script run has no manifest and no
such list.

#### The earlier form

A manifest of `schema_version` 1 is refused when it is installed, with
`manifest_form`, the fields it lacks and how to convert it: the host's
command (`runtime_options::convert_command_`) with the bundle's folder, or
the bare instruction when the host gives none. The converted bundle needs a new
version.

A bundle that was installed in the earlier form stays listed, and its runs can
still be read, replayed and exported. It can't be started: a start is refused
with `manifest_form`, and so is a child started by a run that began after the
database gained manifests.

A run that was open at that moment ends as it began: it, and the runs it
starts, may still start such child bundles. That includes runs started with
`workflow.start` and continued runs, so an earlier bundle that keeps starting
itself this way goes on running until someone cancels it.

An unknown bundle, an unauthorized principal and a retired version all get
the same `not_found` answer, so a start can't discover what is installed.
Refusals are recorded under the request identity (principal and `--key`), so
retrying a refused or accepted request returns the same answer. Reusing a key
for a different start is a conflict. The bundle tables are described in the
[data model](data-model.md).

`run pause`, `run resume` and `run cancel` send the run's last event
sequence with the request, so a run that moves in between (under a running
scheduler, say) is refused as a `conflict`, and that refusal is recorded as
the key's outcome. Without `--key`, the command reads the run again and
retries under a new key, up to 20 times. With `--key`, it tries once and
reports the conflict: the outcome under that key is fixed, so the caller
retries under a new one.

### Host surfaces

`lua-5.5-v0` to `lua-5.5-v2` are always served. `lua-5.5-v3` and `lua-5.5-v4`
resolve extension activity contracts, so they are served only when a
consumer supplies an `extension::registry`. `lua-5.5-v5` adds a
standard-library subset, `json` and `regex`, and is always
served. Without extensions it resolves no contracts, so a v5 script can
complete, interact and hold, but scheduling an activity fails it with
`unknown_contract`. `script` commands default to `lua-5.5-v4` when the
runtime has extensions and to `lua-5.5-v2` otherwise; pass
`--engine-version lua-5.5-v5` to use v5.

`lua-5.5-v6` is v5 plus `workflow.child`, `workflow.children`,
`workflow.child_result` and `workflow.start`, and is always
served. A child names an installed bundle (`name` for the published
version, `name@N` for one), and the run's owner must be authorized for it.
Each scheduler pass starts children, resolves groups, cancels the children
a `fail_fast` group or a closing run leaves live, and writes a closing
run's outcome once its owned children have ended. `run list` shows a parent
that waits on its children as `waiting_children`.

`lua-5.5-v7` is v6 plus an options table on `workflow.activity` (`retry`,
`attempt_timeout_ms`, `timeout_ms`), `workflow.try_activity`, which returns
a failed step as `nil, error`, and `workflow.fail(error_json)`. It is always
served. A call's options are frozen with its command; a call without them
keeps v6's behaviour, where the handler alone decides whether to retry.

`lua-5.5-v8` is v7 plus `workflow.sleep(key, ms)` and
`workflow.sleep_until(key, epoch_ms)`,
and is always served. A sleep records a durable timer and the run waits as
`waiting_timer`, holding no worker or lease; a scheduler pass fires it when
due, and the call returns the recorded fire time in epoch milliseconds.
`sleep` takes 0 to 30 days. `run list` shows a sleeping run as
`waiting_timer`, and `--wait` keeps passing until its timer fires.

`lua-5.5-v9` is v8 plus `workflow.receive(key, name [, {timeout_ms}])`, and is always served. A receive takes the
oldest signal of its name from the run's inbox and returns its payload JSON,
or `nil` when its timeout ran out; `timeout_ms = 0` polls, and without a
timeout it waits as long as it takes. A run with nothing to take waits as
`waiting_signal`, holding no worker or lease, and `--wait` reports it
blocked until something sends: `run signal`, or `runtime::signal` from a
host. A send never touches the run's history, so it can arrive at any time;
a run waiting on that name takes it in the send's own transaction, and
otherwise it stays in the inbox (at most 1,000 unread per run) for the next
receive. A send to an ended run is refused.

`lua-5.5-v10` is v9 plus `require(name)`, and is always
served; see [Lua modules](#lua-modules).

`lua-5.5-v11` is v10 plus narrowed child grants, and is always
served: `workflow.children` takes `grants` on its spec and its items, and
`workflow.child` and `workflow.start` take `{grants = {...}}` as a fourth
argument; see [capabilities and grants](#capabilities-and-grants). The names
are part of a group's digest, so changing them under a recorded group is
nondeterminism; a group that names none keeps the digest it had on v10.

`lua-5.5-v12` is v11 plus [pools](#pools), and is always served: the options of
`workflow.activity` and `workflow.try_activity` take `uses`. Older surfaces
refuse it as an unknown option, and a call without it is recorded as before.

`lua-5.5-v13` is v12 plus [slots](#slots), and is always served:
`workflow.has_slot(name)`, `workflow.slot(key, name, input [, options])` and
`workflow.try_slot` with the same arguments.

`lua-5.5-v15` is v13 plus `hash`, and is always served. It keeps that set of
functions: a surface with a lower number defined later is not part of it. `hash.sha256(text)`
returns the SHA-256 (FIPS 180-4) of the string's bytes as 64 lowercase
hexadecimal characters. It takes a string and nothing else, gives the same
answer on every evaluation, and is charged to the instruction budget by the
bytes it reads, as the other library functions are.

The engine's own binary registers no activities, so its runs can complete,
interact, hold and release. A run that schedules an activity waits in
`waiting_activity` until a process that serves that activity's type and
effect class picks it up: a worker claims only what it serves. With `--wait`, such
a run returns at once as blocked (exit 4), with `blocked: it waits on
activity type <type> (<effect>), which no handler in this process serves`.
`run show` lists the run's pending activities and whether this binary serves
them. The binary can share a database with a consumer that serves its own
activities, and never takes the consumer's work.

### Failures

A run that fails keeps `{"code", "message", "retryable"}` as its error. For a
failure of the workflow itself the message says what went wrong, on every host
surface:

| Code | Message |
|---|---|
| `lua_runtime_error` | the Lua message with its file and line, such as `workflow:12: attempt to index a nil value (local 'plan')`; `workflow` is the entry, and a [module](#lua-modules) has its name. A raised value that is not a string is named by its type |
| `lua_runtime_error` | `workflow:12: the workflow reached its limit of 1000000 instructions` |
| `lua_memory_limit` | `the workflow reached its memory limit of 4194304 bytes`, with a line when one is known |
| `invalid_workflow_source` | Lua's syntax error, with the line |
| `workflow_incomplete` | `the workflow ended without calling workflow.complete` |
| `invalid_workflow_result` | `the result given to workflow.complete is not JSON` |

A message is at most 4096 bytes of valid UTF-8, ending in ` [cut]` when it was
longer. It may quote what the script was given. It is not a decision of the
run: a [replay](#commands) does not compare it, and runs that failed before keep
the message they have.

### Lua modules

On `lua-5.5-v10` and later a workflow can `require` Lua modules. They come from:

- **The bundle:** every `.lua` file in the bundle directory, at any depth,
  other than the entry. A module is named by its path with `/` as `.` and
  without `.lua`: `lib/batch.lua` is `lib.batch`. A name is 1 to 128
  characters of `a-z`, `0-9`, `_` and `.`, and a file that can't be named
  that way refuses the bundle. `script run --modules DIR` and `script check
  --modules DIR` read a directory the same way, leaving the script out.
- **The host:** `runtime_options::lua_modules_`, added to every `lua-5.5-v10`
  or later definition installed through that runtime. A name that is both
  the workflow's own and a host module is refused.

Modules are frozen with the definition: each source is stored once by
digest, and the definition records its name-to-digest map, which is part of
its identity. Reinstalling a bundle with a changed module under the same
version is refused, as a changed entry is, and a script run with changed
modules gets a new definition. A run loads modules only from its
definition's map, so replay never reads the bundle directory or the host's
current modules.

`require(name)` runs a module once per evaluation, in the same sandbox and
under the same memory and instruction limits, and returns what it returned
(`true` when it returned nothing); a second `require` returns the same
value. A name not in the map, a cycle, a module that doesn't load (source
only, never bytecode) and a module that raises are all errors the script can
catch with `pcall`. A module that failed isn't cached, so requiring it again
fails again. There is no `package` table and no file access.

Bundles before `lua-5.5-v10` are read as before: their other `.lua` files
are not modules, and they have no `require`.

### Capabilities and grants

A capability is the only code that touches the world, such as running a
process or reading a file. A host
implements it in C++ and registers it in `runtime_options::capabilities_`,
one per name. The engine ships the interface (`centurion.engine.capability`)
and no capability.

A run holds **grants**: each names a capability and the limits the
capability enforces, as `[{"capability": "kv.lookup", "limits": {"keys":
["a"]}}]` (`limits` defaults to `{}`). A name is 1 to 64 characters of `a-z`,
`0-9`, `_` and `.`. Grants are fixed when the run starts:

- a script run holds what `--grants` (or `run.start_script`'s `grants`)
  gives it, and a bundle run what the manifest's `needs` declares, with its
  [blanks](#blanks) filled from the input;
- a child run and a run started with `workflow.start` hold what their parent
  holds. A child may drop grants but never add one or change its limits. On
  `lua-5.5-v11` the workflow names what it keeps: `grants = {...}`, a list of
  capability names, on `workflow.children`'s spec (the default for its items)
  and on each item, and in a fourth argument to `workflow.child` and
  `workflow.start`. The child then holds only its parent's grants of those
  capabilities, with the parent's limits; an empty list drops them all. A name
  the parent doesn't hold refuses that child, or that start, with
  `capability_not_granted`. Without `grants`, and on older surfaces, a child
  holds everything its parent holds;
- the host's `runtime_options::grant_policy_` sees the principal and the
  requested grants of every run a host starts, from a bundle or a script, and
  may refuse them. The start then fails with `grant_refused` and the policy's
  reason. The engine has no policy of its own.
- after the policy, the host's `runtime_options::start_check_` sees each bundle
  run a host starts (`run start`, `run.start_bundle`) and may
  [hold it](#held-starts) until a person has answered.

Neither is asked about a run that a run starts: a child, or a run started with
`workflow.start`. It gets no more than its starter holds, so what was allowed
for the starter bounds it, also when that has since changed. A script run is
not asked about by the start check.

#### What the start check is told

`runtime::start_subject` gives the run, who starts it, the bundle's name and
version, its grants and slot code, and:

- `content_sha256_`, the bundle's [content digest](#content-digest);
- `kept_host_modules_`, whether the installed bundle lacks one of this host's
  modules, or holds another under that name, so its runs use what it holds;
- `children_`, every bundle it lists in `children`, also through its children,
  once each, by name and version: `installed_`, `content_sha256_` and
  `kept_host_modules_`. A child
  that is not installed, is retired or is not open to the starter is not
  installed, and what it lists is not followed.

No run of the start can start a child that is not among them, and an installed
`name@version` never changes. A child that is missing can be installed while
the run is open, and the run can then start it: a host that approves by digest
refuses a start with a missing child. A start whose bundle lists more than 1024
bundles, counting its children's, is refused with `children_too_many`.

#### Held starts

A host that knows a start asks for more than it may give without a person
answers the start check with a question, and optionally a time limit (at most
365 days; without one, the run's deadline). The run then exists and waits, in
`waiting_user`, with a pending approval under the command key `start.grants`,
which no workflow can use. Nothing of the workflow runs while it waits, across
restarts too.

The host settles it with `runtime::settle_start`, for a principal that owns the
run:

| Decision | Result |
|---|---|
| admit | the run's bundle must not be retired (`still_held`), its grants must still pass the grant policy (`still_held`), and the check is asked again with them: only no question admits (`still_held`). Then the run becomes `pending`, and its deadline moves by the time it was held. A refused admission leaves it held. A host with no start check admits none |
| refuse | the run fails with `grant_refused`, without having run |

An ordinary answer to the question (`interaction.answer`) is refused with
`held_start`. A start nobody settles within its limit fails with
`grant_unanswered`: the run never runs and nothing is granted, and an answer
given after the limit is refused. A held run can be cancelled, or paused; a
pause does not stop the limit, and a paused start is resumed before it is
settled. A start request repeated with its key returns the same held run.

A call reaches the capability with its **context**: the
run, activity, attempt and position, a cancellation token and deadline, and
who is calling. `root_run_id_` is the root of the run's tree (a root run's own
id; a child run and a continued run carry their root's; a run started with
`workflow.start` is a root of its own), so a capability can
keep one resource for a whole tree. `caller_` is the frozen definition the run
executes: `definition_id_`, `name_`, `version_`, `source_sha256_` and `origin_`
(`builtin`, `file`, `generated` or `imported`; a bundle's is `file` and a
script's is `generated`), so a capability can admit a call by provenance.
`granted_by_` has the same shape and is the definition of the run whose start
fixed the grants and their limits: a root run's own, a child's or a continued
run's root's, and for a run started with `workflow.start` its starter's, through
every start. Admit by provenance on both. `caller_` alone does not hold: a
script that holds a grant can run an installed bundle as a child or start it
detached, and the bundle's calls report `file`, under grants and limits the
script chose. The origin says how a definition entered the engine, not that
anyone reviewed it, and neither field says who chose the run's input. A context
a host builds without a run reads `generated`. `activity_type_` is the
registered type of the activity making the call, such as `name@1`, the same
for every call of an attempt and empty in a context nobody filled,
so a host can observe or admit a capability's calls by the activity that makes
them. The fields are not recorded in the effect log and change no grant rule.

A native contract's required capabilities are capability names. Before an
attempt starts, the worker checks that the run holds a grant for each one;
if not, the attempt fails with `capability_not_granted`, naming the missing
grants, not retryable, and the handler, native or a remote worker's proxy,
never runs. A name with no registered capability can still be required and
granted, as a permission. A run that started before grants existed holds
none, so its activities that require a capability fail this way. `run show`
lists a run's grants.

### The effect log

Every capability call a run makes is recorded in its **effect log**, a stream beside the history that
replay never reads. A native handler gets an attempt's calls from
`runtime::attempt_calls_for(claim, cancellation)`; each `call(name, input)`
checks the run's grant, writes the call `started`, calls the capability, and
then records it `finished` or `failed`. Calls are numbered from 0 in the
order an attempt makes them. A call refused before it reaches a capability
(no grant, nothing registered) is not recorded. If the start can't be
written, the capability isn't called and the call fails with
`effect_log_unavailable`, retryable.

A row keeps the capability's name, contract version and implementation
label (so a substitute never passes for the real one; the label is the
descriptor's, or what the capability's `implementation_of(input)` answers
when several implementations answer behind one name, at most 64 bytes), the rule resolved
for the call, the SHA-256 of its minified input, its timing, and the
**record form** the capability returned, never the value the activity saw.
Rows settle once and are never deleted (schema triggers).

A run's effect settings are fixed at its start, and a child or a
continuation holds its lineage's. A start sets them with `--effects` (or a
start's `effects`):

- `capture`: `full` (the default) records inputs and outputs; `metadata`
  records everything else.
- `retention_ms`: once a call's activity is settled and this long has
  passed since the call settled, `run prune-effects` drops its payloads and
  keeps the row. Without it, payloads are kept.
- `unclear` and `park_timeout_ms`: what an unclear once call does; `park` by
  default.

The budget's `effect_log_bytes` (default 64 MiB) caps the payload bytes a run
records. A call whose input or output would pass it is recorded without its
payloads, as `ceiling`; the call itself isn't refused. `run effects` lists a
run's calls.

### Pools

A **pool** is a number of slots that activities, and callers outside a run,
share: however many runs there are, no more is held at once than its
capacity. The engine has no pool of its own. The host names them when it
opens the runtime:

```cpp
auto host = runtime::runtime::open({.database_ = {.path_ = "app.db"},
                                    .pools_    = {{{.name_ = "build", .capacity_ = 2}}}});
```

A name is 1 to 64 characters of `a-z`, `0-9`, `_`, `.` and `-`. The pools are
kept in the database, so every process on it keeps to the same numbers:

- `pools_` with a value **replaces** the database's pools. The last host to
  open with one decides, for every process; a pool it leaves out is removed.
- `pools_` without a value leaves them as they are.
- When a capacity is lowered, holders keep their slots, and nothing new starts
  until what it asks fits. An activity that asks more than the capacity, or a
  pool that is gone, fails with `resource_exhausted` (`pool_capacity`); a
  waiting outside caller that asks more is dropped.

`centurion-workflow` itself sets no pools.

**An activity** says what it uses in its call's options:

```lua
workflow.activity("compile", "example.compile@1", input, { uses = { build = 1 } })
```

An unknown pool, fewer than one slot, more than the capacity or a wrong type
fails the run with `invalid_argument`. A run started through a bundle may use
only what the manifest's `pools` states, and none of a pool it leaves out; a
start of a bundle that names a pool the database doesn't have is refused with
`pool_unavailable`. A child run is held to its own bundle, not its parent's.
A script run may use any pool.

The claim that starts an attempt takes its slots, all pools together or none,
and the attempt gives them back however it ends: success, failure, retry,
cancellation, timeout, parking, a released or expired lease. The slot goes back
when the attempt is recorded as ended, which for a cancellation is when it is
asked for: a handler that is slow to stop works on for a moment beside whoever
has the slot next. A waiting
activity has no attempt, so it holds nothing, and its attempt's deadline has
not begun. Activities that use no pool are claimed as ever while a pool is
full.

**The queue.** Requests stand in one line, across activities and outside
callers, in the order they asked: an activity when it is scheduled. One that
returns to pending after a retry's backoff goes to the back. One that returns
because its attempt's lease was released or lost, or after a reconciliation,
keeps its place, so the oldest work goes first again.

The whole rule, for a waiting request:

- It is **ready** when it waits for nothing but slots. An activity is not ready
  while its run is paused, cancelled or stopping; once its `timeout_ms` has
  passed; while its run is at its own activity concurrency ceiling or its bytes
  are all reserved; when its budget can never admit it (it is then claimed only
  to be failed); or while no worker that has claimed or renewed a lease within
  one lease serves its type and effect class. An outside caller is ready while
  its request exists.
- It **holds its place** when it is ready and a worker that serves it has room:
  fewer activities than it may run at once, in all and of that type. A caller
  outside a run always has room.
- It **starts** when, for every pool it names, the slots held, plus those of
  every older request that holds its place, plus its own, are within the
  capacity, and, for an activity, a worker with room claims it.
- It **waits for a slot** while it is ready and that sum is over a capacity,
  whether or not a worker has room. Only then does the run's deadline stand
  still.

So nothing passes an older request that could start once slots are free, and one
that asks every slot of a pool is not starved by small ones. One that isn't
ready, or that only full workers serve, holds nothing back and keeps its place:
others may pass it until it holds its place again. A request takes every pool
it names at once, so two requests cannot deadlock. A holder that waits for a
second request can: a step that holds `build` and runs a program that asks for
`build` again from outside may wait for itself. Ask for everything in one
call. A remote worker serves a contract only while it holds an attempt of it or
asks for work, so while it is busy with other contracts a step for this one is
not ready.

**The run's deadline** stands still while any activity of the run's tree waits
for a slot, as above: it moves by that time, counted once
however many wait at once, also while other activities of the run are
running. Time spent waiting for anything else does not move it, and a restart
loses nothing. A call's own `timeout_ms` does not move: it counts from
scheduling, waiting included.

**Outside a run**, a caller of the daemon asks for slots with
[`pool.acquire`](protocol.md#slots-outside-a-run), or in C++ with
`client::pool_slot`, and stands in the same line. `pool list` and
`runtime::pools()` show who holds and who waits.

### Lua activities

A Lua activity is an activity contract whose implementation is Lua code over
the run's capabilities. The host
registers it with `registry::register_lua_activity(descriptor, source)`: the
source, the modules it may `require`, the surface it was written for
(`lua-5.5-activity-v1`) and, optionally, its own memory and instruction
ceilings. Its effect class must be `idempotent`. A workflow calls it as it
calls any activity, with `workflow.activity(...)` and its call options;
nothing changes on the workflow side. The `lua-activity`
[example](../src/examples/lua-activity/README.md) shows one.

`lua-5.5-activity-v1` gives the code:

- `input`, the activity's input, decoded;
- `capability.call(name, input, options)`, which returns the capability's
  value, decoded, or raises a failure value, `{code, message, retryable}`,
  that `pcall` can catch;
- `require(name)` over its modules and the host's;
- the standard library of `lua-5.5-v5`, `json` and `regex`; no `io`, `os`,
  clock or randomness except through capabilities.

`lua-5.5-activity-v2` is v1 plus `hash.sha256`, as
[`lua-5.5-v15`](#host-surfaces) has it.

The code's return value is the activity's result. An error it raises with a
string `code` is its failure, retryable only if it says `retryable = true`;
any other error is `activity_error`, not retryable. The `code`,
`message` and `retryable` are read from the raised table itself: one reached
through a metatable is not seen. The memory and
instruction ceilings (64 MiB and 100 million instructions by default) fail
the attempt with `resource_exhausted`, retryable, and the attempt's
cancellation or timeout stops the code at its next instruction check. A
failure's `code` and `message` are each kept up to 4096 bytes: a longer one is
cut on a whole character and ends in ` [cut]`, and each byte that is not part
of a UTF-8 character is replaced by U+FFFD.

A retry starts the code from the top. Each `capability.call` then follows
these rules, by its position in the attempt's call order and the digest of
its input:

1. A call an earlier attempt finished returns that value, recorded
   `memoized`, without calling the capability. The value comes from the
   record when the record is the value (`output_is_value`), and otherwise
   from the worker's memory while the process lives.
2. `fresh = true` calls the capability again.
3. A call that was started and never settled, or that failed, runs again.
4. Except a once call (`once = true`, or a capability whose default is
   `once`; `again = true` overrides that default) that was started and never
   settled. A once call recorded as failed runs again by rule 3, also one that
   a stop of the daemon or an attempt timeout cut off: it may then be made
   twice. A call that fails after its attempt lost the lease is not recorded
   as failed, so it stays unsettled. If a once call's outcome is unclear, its `check` function, if given, is called with the input and
   returns `{happened = true, value = ...}`, recorded as the call's result,
   or `{happened = false}`, and the call runs. Without a check, the activity
   parks in `reconciliation_required`, or fails with
   `effect_outcome_unknown`: the run's `unclear` setting decides, and a
   call's `unclear = "park"` or `"fail"` overrides it. The run's
   `park_timeout_ms` fails a park nobody reconciled in time. A once call
   that finished but whose value is gone (after a restart under `metadata`
   capture) is unclear too.

The first attempt pins the code it ran, with its modules, and every retry
runs the pinned code, even if the host has registered other code since.

The Lua runs on a thread of its own, one for every attempt the registered
Lua activities may run at once, and blocks there on each capability call,
which runs on the runtime's Lua executor. Lua activities run in the engine's
worker only: a remote worker doesn't serve them. They are meant for a
runtime whose scheduler runs on its thread (`start`, `run_until_settled`, a
daemon): under `drain`, the effect log is written from the draining thread,
so a call made after a drain returns waits for the next one. `drain` also renews
no lease while a call's code runs: an attempt that outlives its lease under
`drain` is dropped, as after [a suspended host](#a-host-that-was-suspended),
and the activity is recovered and may be claimed again.

#### Activities of a bundle's own

A bundle may bring [Lua activities](#lua-activities) as files of its own, so
that its workflow needs no step from the host. The manifest names them:

```json
"activities": [{ "name": "rank", "module": "steps.rank", "surface": "lua-5.5-activity-v2" }]
```

- `name` is what the workflow calls: 1 to 64 characters of `a-z`, `0-9` and
  `_`, so no contract of a host's has it;
- `module` is one of the bundle's own [modules](#lua-modules), here
  `steps/rank.lua`; neither the entry nor a host's module;
- `surface` is the version of the activity functions it was written for.

A bundle has at most 16, and its `engine_version` has to be `lua-5.5-v15` or
later: an engine that does not know `activities` does not serve that surface,
so on a shared database it leaves such a run waiting instead of ending it. Each
file has to parse, or the bundle is not installed. The workflow calls
one as it calls any activity, with the same options:
`workflow.activity("go", "rank", input_json)`, or `workflow.try_activity`. It
is recorded as an activity of type `bundle_step@1`, so a replay reads its
result and runs no code, and a capability sees that type in its context and can
tell the bundle's code from the host's activities. The name means something in
the runs of that bundle only: a child calls its own.

The code is what a Lua activity is: a fresh sandbox for each attempt,
`capability.call` over the grants of the run and nothing else, `require` of the
definition's modules, 64 MiB and 100 million instructions, and retries call by
call. It is part of the bundle, so of its [content digest](#content-digest),
and a change needs a new version. At most 4 attempts of bundles' activities run
at once in a process.

A failure's message begins with `step <name>:`. An error of the code then gives
the module and line (`step rank: steps.rank:2: …`), and a limit is named with
its number (`step rank: the activity's instruction limit of 100000000 was
reached`). The input of a call is wrapped once, so it may nest 255 deep.

**A host has to allow it** with `runtime_options::runs_bundle_activities_`,
which is off by default, since the code may call any capability its run holds,
with any input the grant admits. Where it is off, a start of such a bundle is
refused with `bundle_activities_refused`, and a child's call of one fails with
that code. That ends the run also through `workflow.try_activity`, as
`step_unavailable` does: neither is a failure of the step for the workflow to
handle, and the error carries `fatal: true`. `centurion-workflow` allows it, and registers no capability.

**A stand-in.** A host that tries a workflow, over a database of its own, may
set `runtime_options::bundle_activity_stand_in_`. The runtime asks it before
each attempt, with the claim, the activity's name and what the workflow gave
it; it returns the attempt's outcome, or nothing to let the file's code run. One
that throws fails the attempt with `stand_in_failed` and what it said.
The bundle, its digest and the recorded call are the same either way. No
manifest, start, command or daemon operation can set one.

### Slots

A slot is a place in a bundle that a project's own code can fill. The
bundle's manifest names it and says what a call is given and returns, as two
[contracts](#contracts):

```json
"slots": [{ "name": "check",
            "input":  { "required": { "unit": "string" } },
            "output": { "required": { "checks": "array" } } }]
```

A start through the bundle may give code for its slots:
`bundle_start::slots_`, or `slots` of
[`run.start_bundle`](protocol.md#runstart_bundle). The engine does not ask
who approved the code: a host turns this on with
`runtime_options::accepts_slot_code_`, approves the code before it passes it
on, and sees it again in its start check (`start_subject::slots_`), also when
it admits a [held start](#held-starts). Each slot's code is one Lua file of at
most 64 KiB, in the form of a [Lua activity](#lua-activities)
(`lua-5.5-activity-v1`). It can load no other file, not even a host's module.

The run keeps a copy, with the version of the functions it was written for,
and passes it to each run it starts, by `workflow.child`, `workflow.children`
or `workflow.start`. The copy never changes and is never deleted, so **approved
code must hold no password, key or other credential**. Whatever file it came
from is not read again, and a run that holds a copy runs it on any later engine
that serves the database, which keeps serving that version of the functions.

A run can call a slot when it holds a copy and its **own** manifest names the
slot. On `lua-5.5-v13`:

```lua
if workflow.has_slot("check") then
  result = workflow.slot("check-1", "check", input_json)
else
  result = workflow.activity("check-1", "my.own.step@1", input_json)
end
```

`has_slot` is fixed at the run's start, so a replay answers the same.
`workflow.slot` takes the call options of `workflow.activity`, `uses` too, and
returns the result's JSON. It is one recorded step, an activity of type
`slot@1`: a replay reads its result and runs no code. The code holds the
grants of the run that calls it and no more. A retry, and a step that a
restart cut off, start again from the copy and follow the rules of a
[Lua activity](#lua-activities): a finished call is not repeated, and a once
call with an unclear outcome, such as a command cut off half way, parks for
the run's owner unless the call says it may run again. At most 4 attempts of
slot calls run at once in a process.

A step that parked waits for its run's owner, and no command settles it: the
owner cancels the run, or starts it with `park_timeout_ms` in its effect
settings (`--effects`), which fails a step nobody settled in that time with
`effect_outcome_unknown`. That fails the run through `slot`; `try_slot` returns
it with `kind: "error"`, as it returns an unclear call under `unclear = "fail"`.
Without `park_timeout_ms` the step keeps waiting.

A call of a slot the run can't call fails the run with `slot_unavailable`. The
step fails, and is not tried again, with `slot_input` when the input breaks the
contract, `slot_result` when the result does, and `slot_failed` when the code
raises an error it gave no `code`, or does not load.

`workflow.try_slot` is to `workflow.slot` what `workflow.try_activity` is to
`workflow.activity`: it returns the result's JSON, or `nil` and the failed
step's error as JSON, with its `code`, `message`, `retryable` and `kind`:

| `kind` | The step failed because |
|---|---|
| `error` | the code raised an error, did not load, or a call of its own failed it |
| `contract` | the input or the result breaks the slot's contract |
| `limit` | the code reached its memory or instruction limit, the attempt or the step timed out, or the result is larger than the attempt reserved |

A run does not go on past a fault of the copy itself. A slot it can't call
(`slot_unavailable`) and a copy whose source is missing or is not the one its
digest names (`slot_code_fault`, from `slot` as from `try_slot`; `has_slot`
still answers true, so the run never takes its own step in the copy's place)
fail the run; so do the budget refusals that
`try_activity` never returns, and a cancelled step.

A result is held to what its attempt reserved of the run's result bytes: 256 KiB
under the default budget (`result_bytes` 1 MiB shared by 4 activities at once).
A larger one fails the step with `result_exceeds_reservation`, after the code
has run, its commands included.

A start is refused with `slot_not_accepted` by a host that takes no code,
`slot_not_named` for a slot the manifest does not have, and
`slot_code_invalid` for code that is empty, too long or given twice. A start
without code is unchanged, its request digest included.

## Client mode

A command that starts a run (`run start`, `script run`) or acts on one
(`interaction answer`, `run signal`, `run pause`, `run resume`, `run cancel`)
reaches the daemon as `--daemon` says:

| `--daemon` | When a daemon serves the database (its lock is held) | When none does |
|---|---|---|
| `never` | a start is refused; an answer, signal or control is made in-process | in-process |
| `join` (the default) | through that daemon, if it serves this binary's schema | in-process |
| `auto` | through that daemon, if it is this binary's | start one on demand, then go through it |

Through a daemon:

- Before it sends anything that starts or changes something, the command checks
  the daemon. Under `join` it must serve this binary's schema (`welcome.schema`;
  a daemon that sends none is older); under `auto` its `server` and `contracts`
  must be the binary's too. If not, it exits 1 with `error: conflict: ...`,
  naming `serve stop --database <db>`, and the daemon it refuses has been asked
  for nothing. `serve status` and `serve stop` work with a daemon of any version.
- A start, a signal or an answer has one request key, `--key` or a new one, for
  the daemon and in-process. When a daemon takes one and goes away before it
  answers, asking again, of the next daemon or in-process, finds what was done.
  `run pause`, `run resume` and `run cancel` ask a next daemon under the same
  key, but in-process they are a new request.
- When the daemon does not answer within 30 seconds, or goes away and the next
  one is a daemon the command refuses, the command says that the request may
  have been carried out, and which command shows it.
- The command connects to `<database>.sock` with `--principal` as the scope,
  so the run's owner is the same principal as in-process. A
  `--principal` that can't be a scope (1 to 64 of `a-z`, `0-9`, `.`, `_`
  and `-`) is a usage error.
- A start: the daemon starts the run and evaluates it, with the activities it
  serves. Without `--wait` the command prints the run and exits. With
  `--wait` it follows the run over the socket until it settles, then prints
  it and exits with the run's [exit code](#exit-codes). A run waiting on an
  activity the daemon doesn't serve exits `4` at once, with `blocked: it
  waits on activity type <type> (<effect>), which the daemon doesn't serve`.
- An answer, signal or control is the protocol's
  [`interaction.answer`](protocol.md#interactionanswer),
  [`run.signal`](protocol.md#runsignal) or
  [`run.pause`, `run.resume`, `run.cancel`](protocol.md#runpause-runresume-runcancel),
  under `--key` or a new key, and prints as it does in-process. The same key
  replays in-process and through the daemon. The protocol takes no
  lineage, so `--lineage` is a usage error through a daemon.
- A refusal prints as `error: <code>: <message>`, with the protocol's code,
  and exits 1; `invalid` exits 2. A daemon may withhold `interaction.answer`
  and `run.signal` from socket callers:
  they are then `error: unsupported: this daemon does not serve <op>`.
- A daemon that holds the lock but doesn't answer yet (starting, or retiring
  with its socket gone) is waited for, up to `--daemon-wait`. One that
  retires before it answers is asked again once: under `join`, once its lock
  is released, the command acts in-process; under `auto` it starts the next.

Under `never`:

- `--local` on a start is the same as `--daemon never`. A start is refused
  while a daemon serves the database, with `conflict: database is served by
  pid N; --local is refused while a daemon serves it` (or `--daemon never is
  refused`), because two processes would evaluate the same runs.
- An answer, signal or control is made in-process, as before client mode
  covered them. The store is safe to write beside a daemon, so this is
  allowed; it is also the route that a daemon withholding direct actions
  doesn't see. Within one uid that is a route rule, not an authority.

Under `auto` (starting on demand):

- When no daemon serves the database, the command starts the binary's
  daemon command, detached, as `<program> --database <database> <words>
  --idle-exit <cooldown>`, with its output appended to
  `<database>.serve.log`, and waits up to `--daemon-wait` for it to answer.
  For `centurion-workflow` the command is its own executable with `serve`,
  and the cooldown 60 seconds. Clients that race start at most one daemon
  that serves: the others exit at once on the lock.
- It joins a daemon only if its `welcome.server`, `welcome.schema` and
  `welcome.contracts` are the binary's own; otherwise it exits 1 with
  `error: conflict: ...`, saying how to stop that daemon. It never replaces
  one. A daemon started by hand with `--remote-contracts` serves more contracts
  than the binary, so `auto` refuses it; `join` checks the schema only.
- The daemon outlives the command and retires after its cooldown once idle.
  `serve status` says why it is still up; `serve stop` stops it.

Read-only commands always read the file directly, as the same principal. A
daemon started with `--socket` elsewhere isn't found: client mode uses the
default socket.

### A host that was suspended

Leases are read on the wall clock, so a machine that sleeps, or a process that
is stopped, for longer than a lease (30 seconds by default, renewed every 10)
comes back with the leases of its running attempts over. Each such attempt is
dropped: its handler is told to stop, it commits nothing, and recovery treats
the activity as it treats any expired lease, by its effect class. A `once`
call that was under way is not recorded as failed, so it is unclear, and is
parked or failed as its run says. An attempt that lost its lease, or was told to stop, starts no further
capability call. The daemon and its other work go on.

A scheduler that ends on an error moves no run. The daemon then retires and
exits with that error, so that the next one recovers.

### Updating under a running daemon

A newer program may bring a migration that the daemon still running from the
older one does not know. So, while another process holds the daemon lock of a
database that has a migration pending, opening it migrates nothing and fails:

```
a daemon is serving <database>; stop it (serve stop --database <database>), then run this again
```

`serve stop` ends the daemon even with work running, which the next daemon
recovers; `serve status` says first what it is doing. The command line prints
the message and exits 1. A program that embeds the engine gets `conflict` from
`runtime::open` and from `store::migrate`; its own command may differ, and it
should name it. The daemon takes its lock before it opens its database, so it
migrates at its own start; a command that meets one doing so waits up to a
second for it before it refuses. While a program migrates, it holds the lock
shared, so no daemon starts in between: one started then waits a quarter of a
second and otherwise gives up as for a served database. A database with nothing
pending opens as before, and so does one in memory. A lock left by a process
that ended is not held. A lock file that cannot be read refuses the migration.

The lock lies beside the path the daemon was given. A daemon started through a
link to the database file is not seen by a program that opens the file by its
own path: give a daemon and its clients the same path.

### Opening for reading only

A program that embeds the engine can open the database so that it cannot change
it, with `runtime_options::read_only_` (or `store::options::read_only_`, which
`runtime::open` honours the same way). No `centurion-workflow` command does so
yet. The path stays a plain path.

- The file is opened with SQLite's read-only flag and is never created.
- Nothing is migrated, and no daemon lock is taken or made. An older schema,
  or a file with none, fails with `schema_older`: open it for writing to
  migrate it. A schema this program does not know fails as a writable open
  does.
- Nothing is recorded: no extension contracts and no pools (`pools_` is not
  read). A contract never recorded is no error; `check_script` and `replay`
  run with it.
- A call that would write fails with `read_only`: `start`, `recover`, `drain`,
  `run_until_settled`, `signal`, `settle_start` and the run starts on the
  runtime, the writing operations of its repositories, and `store::migrate`.
  `runtime::read_only()` says which kind of runtime a caller has. A repository
  call with nothing to write may answer as usual, or with its own error:
  `fire_due_sleeps`, `settle_signal_waits`, `settle_pools` and
  `mark_pool_worker_full` answer success when nothing is due.
- `transport::server::start` refuses such a runtime.
- Queries work beside a live writer and read a write-ahead log that is not
  yet folded into the database. The database and its log are not written.

SQLite shares a database in WAL mode through `<database>-shm`, which a reader
also writes. Where the database was closed cleanly, a reader makes an empty
`<database>-wal` and the `-shm` file beside it and leaves them. Where the
folder cannot be written and those files are not there, the open fails with
`open`; beside a writer's files it reads.

## Telemetry

`centurion-workflow`, including `serve`, exports OpenTelemetry when its
environment asks for it (the module is in
[libraries](libs/README.md#centurionenginetelemetry)):

| Variable | Meaning |
|---|---|
| `OTEL_EXPORTER_OTLP_ENDPOINT` | the collector's OTLP/HTTP base URL, such as `http://localhost:4318`; unset, nothing is sent and no socket is opened |
| `OTEL_SDK_DISABLED` | `true` turns telemetry off whatever the endpoint |
| `OTEL_SERVICE_NAME` | the resource's `service.name`; `centurion-workflow` by default |
| `CENTURION_OTLP_ALLOW_REMOTE` | `1` allows a host that is not loopback; there is no TLS, so without it such an endpoint is refused |

A refused endpoint (`https`, a host that is not loopback, or a malformed URL)
prints one `telemetry:` line on stderr and the command runs without
telemetry. With telemetry on, the engine's log records go to OTLP logs as
well as to stderr. A consumer's binary installs the exporter the same way,
with its own service name:
`telemetry::install_from(telemetry::process_environment(), "<service>")`,
then `log::set_sink(telemetry::log_sink())` to bridge its log records, and
restores the default sink and shuts the returned pipeline down before it
exits.

What the engine exports, and what each signal means, is listed under
[the run lifecycle's signals](libs/README.md#the-run-lifecycles-signals).

## Exit codes

| Code | Meaning |
|---|---|
| 0 | success; with `--wait`, the run completed |
| 1 | the command failed, or a request was refused (`error: <code>: <message>`) |
| 2 | invalid arguments: a parse error, a value of the wrong kind, or a command named without its subcommand |
| 3 | with `--wait`, the run ended `failed`, `cancelled` or `nondeterministic` |
| 4 | with `--wait`, the run is waiting on something outside the engine (an interaction answer, a resume), or nothing in this process can move it (`blocked: <reason>` on stderr) |
| 5 | `run replay` diverged from the recorded history |

`--wait` returns once the run is *settled*: it has finished, or it is waiting
on something outside the engine (`waiting_user`, `paused`). It also returns,
at once, when the run is *blocked*: the scheduler has gone idle, with nothing
in flight and nothing it can dispatch, and no timer or expiry falls before
`--timeout`. A run for a host surface this binary doesn't serve, or one that
needs a resume, is blocked. The run prints as usual, the reason follows on
stderr, and the exit code is 4. Only a run that is still moving when
`--timeout` passes is an error (`did not settle in time`, exit 1). This is
the `command` scheduling policy.

A command's recovery leaves alone a run another process is evaluating: that
process holds an evaluation lease on it, and the command waits for the lease
to end or the run to move. If that process died, the command takes the run
back once its lease expires, 30 seconds at most by default.

## Help and errors

Help, usage and parse errors come from the command tree
([etcli-cpp](https://github.com/locusipse/etcli-cpp)), so every binary built
on the families writes them in one format. `--help` or `-h`, before or after a
command's words, writes that command's page to stdout and exits 0: its summary,
its usage line, its arguments and options, the global options it inherits,
and its subcommands.

```text
$ centurion-workflow run start --help
start a run of an installed bundle

Usage: centurion-workflow run start [OPTIONS] <bundle>

Arguments:
  bundle                          name (published version) or name@version

Options:
      --input <text>              input JSON (default: {})
      --key <text>                idempotency key (default: a new one)
      --wait                      wait until the run settles (through the daemon when one serves the database)
      --timeout <uint>            seconds to wait with --wait (default: 600)
      --local                     start and evaluate in this process; refused while a daemon serves the database
      --effects <text>            effect log settings as JSON: capture, retention_ms, unclear, park_timeout_ms

Global options:
      --database <path>           SQLite database file (default: centurion-workflow.db) (env: CENTURION_WORKFLOW_DATABASE)
      --principal <text>          acting principal (default: local)
      --json                      machine-readable output
      --daemon <never|join|auto>  how a command reaches the engine daemon (default: join)
      --daemon-wait <duration>    how long to wait for a daemon to answer, such as 10s (default: 10s)
```

A parse error is one line on stderr and exit 2, and no handler runs:
`error: unrecognized command 'nosuch'`, `error: unrecognized option '--bogus'`,
`error: missing required argument <bundle>`,
`error: unexpected extra argument 'extra'`,
`error: invalid value for '--timeout'` (a value that is not of its option's
kind), `error: unrecognized choice value 'sometimes'` (`--daemon`,
`interaction list --status`) and `error: invalid value '': must not be empty`
(an option that takes text or a path, given empty). A command word that only
groups others, or no command, is a usage error too:
`error: run needs a subcommand; run --help lists them`, and
`error: no command given; --help lists them`. When an unknown command, option
or choice value is within two edits of a known one, the error ends with a
suggestion: `error: unrecognized command 'ruun'; did you mean 'run'?`.

What an option takes is part of its declaration. Durations (`--daemon-wait`,
`serve --idle-exit`) are a number with a unit, `ms`, `s`, `m` or `h`, or a bare
number of seconds; the `--timeout`s and `serve --max-frame-bytes` are
unsigned integers, so a negative or fractional value is a parse error. A
handler that fails returns a failure named for its exit code, and the
failure hook of the runner writes the handler's `error: <code>: <message>` or
`blocked: <reason>` line to stderr and exits with the code of the table above;
only the parser's own messages are etcli-cpp's.

## Layout

```text
src/commands/                      centurion.engine.commands: the command families
  commands.cppm                    exports every family, and engine_entries(session&)
  tree.cppm                        the capacity profile, declare, tree_defaults, global_options, field(), handlers_of()
  context.cppm                     exit codes, the per-invocation context, the session, the failure hook
  handlers/shared/                 rendering, failure reporting, driving a run to settlement
  handlers/db/                     db migrate, db status
  handlers/bundle/                 bundle install, list, publish, retire
  handlers/script/                 script check, script run
  handlers/definition/             definition modules
  handlers/run/                    run start, list, show, history, effects, prune-effects, pause, resume, cancel, signal, replay, export
  handlers/interaction/            interaction list, interaction answer
  handlers/pool/                   pool list
  handlers/serve/                  serve, serve status, serve stop
  commands.t.cpp                   the families as a consumer binary uses them
src/cmds/centurion-workflow/
  main.cpp                         telemetry, then runs the application
  application.cppm                 tree: centurion-workflow's global options plus every family; run()
  command-surface.txt              the command paths and option names from before the commands became etcli-cpp trees, as test data
  centurion_workflow.t.cpp         end-to-end tests, and the surface test, through run()
src/examples/custom-cli/           a consumer's own command line: some families, a command of its own and one in `run`'s group
```

Each `handlers/<domain>/` directory owns one command family, in three
parts. `<domain>_family()` returns its subtree, a compile-time value, and takes a
consumer's extra subcommands for its group
([building another binary](#building-another-binary)). `<domain>_entries(session&)`
returns its handlers, bound to a [session](#building-another-binary), as a
tuple of `etcli::on<"path">(handler)` entries. The handlers behind them take
`(context&, <command>_arguments const&)` and return an `exit_code`: the
entries read the command's typed values from the invocation
(`field<"--input">(call)`) and the session opens a fresh `context` for each
invocation from the global options.

The families are public API:
any binary built on [etcli-cpp](https://github.com/locusipse/etcli-cpp) may
compose them, and this page documents them once for all of them. An
incompatible change to a command, option, exit code or `--json` output raises
the engine's major version.

### Building another binary

A consumer builds its own binary so that the commands serve its own
activities. Its command tree is a constant, and it composes it at compile
time from four things: the global options with its own defaults, the families
it wants, commands of its own, and the handler table that goes with them. The
runtime composition that carries its extensions
(`runtime_options::extensions_`, which turns on the contract-resolving host
surfaces) goes to a `session`, and the session builds the options `etcli::run`
takes. The [custom-cli example](../src/examples/custom-cli/README.md) is a
complete binary that composes `db`, `bundle` and `run` with a command of its own
and a command in `run`'s group; these are its pieces.

The defaults that sit in the tree are a constant, because the tree is
(`tree_defaults`). The ones that don't (the daemon `--daemon auto` starts, its
cooldown, the server name) go to the session as `daemon_defaults`.

```cpp
inline constexpr commands::tree_defaults defaults{.database_variable_ = "CUSTOM_CLI_DATABASE",
                                                         .database_file_     = "custom-cli.db",
                                                         .principal_         = "local",
                                                         .daemon_mode_       = commands::daemon_mode::never};
```

A tree is a template argument, so its size is a compile-time bound, a
capacity profile (`etcli::capacities`): the most commands, options and
positionals per command, and characters of names and of help text it holds.
The families, the shared options and `global_options` are generic over it (`db_family<Caps>()`,
`global_options<defaults, Caps>()`, `declare_for<Caps>`), and the default,
`tree_capacities`, is the one `centurion-workflow` uses, so a call without
`<Caps>` gives that profile. A binary chooses its own when its tree is larger
or smaller than the default; this one needs fewer commands (24):

```cpp
inline constexpr etcli::capacities capacities{.max_name_          = 32,
                                                     .max_text_          = 80,
                                                     .max_aliases_       = 1,
                                                     .max_candidates_    = 4,
                                                     .max_options_       = 6,
                                                     .max_positionals_   = 2,
                                                     .max_group_members_ = 2,
                                                     .max_constraints_   = 1,
                                                     .max_children_      = 16,
                                                     .max_nodes_         = 24};

using declare = commands::declare_for<capacities>;
```

The tree places each family's subtree under the root, next to the global options
(`global_options<defaults>()`: `--database`, `--principal`, `--json`,
`--daemon` and `--daemon-wait`, with the names and environment variable
every binary has) and any command of its own:

```cpp
inline constexpr auto tree =
    declare::cmd({.name_        = "custom-cli",
                  .summary_     = "A command line built from some of the engine's commands",
                  .options_     = commands::global_options<defaults, capacities>(),
                  .subcommands_ = declare::subcommands(
                      commands::db_family<capacities>(), commands::bundle_family<capacities>(),
                      commands::run_family<capacities>(
                          declare::cmd({.name_ = "latest", .summary_ = "show the newest run the principal owns"})),
                      declare::cmd({.name_    = "tally",
                                    .summary_ = "count the runs the principal owns",
                                    .options_ = declare::options(declare::opt({.long_name_   = "--live",
                                                                               .description_ = "only runs that are not finished",
                                                                               .value_       = etcli::value_kind::boolean}))}))});
```

A command of its own declares its options with kinds
(`etcli::value_kind::boolean`, `unsigned_integer`, `duration`, `path`,
`choice`), and a validator where it checks a value, such as the engine's
`non_empty`. A value of another kind is a parse error before any handler
runs. The handler reads typed values and returns an `exit_code`; the session
opens the same `context` the families get, from the global options:

```cpp
// What `tally` reads from its invocation.
struct tally_arguments {
  bool live_{}; // `--live`
};

// `tally`: the context carries the database and principal the global options named, as it does for the families.
auto tally(cmd::context& invocation, tally_arguments const& arguments) -> cmd::exit_code {
  auto host = runtime::runtime::open(invocation.options_);
  if (!host) {
    invocation.failure_ = std::format("error: {}", host.error().message());
    return cmd::exit_code::failure;
  }
  auto runs = host->workflows().owned_runs_page(
      invocation.principal_, store::run_filter{.live_only_ = arguments.live_, .status_ = std::nullopt}, std::nullopt, 1000);
  if (!runs) {
    invocation.failure_ = std::format("error: {}", runs.error().message());
    return cmd::exit_code::failure;
  }
  if (invocation.json_) {
    invocation.out_ << std::format(R"({{"runs":{}}})", runs->size()) << '\n';
  } else {
    invocation.out_ << std::format("{} run(s)\n", runs->size()) << std::flush;
  }
  return cmd::exit_code::ok;
}
```

A family function takes, after its capacity profile, subcommands of the
consumer's own and places them in the family's group, after the engine's
commands.
The tree above adds `run latest` to the engine's `run` group this way. Every
family function takes them: `db_family`, `bundle_family`,
`script_family`, `definition_family`, `run_family`, `interaction_family` and
`serve_family`, and `pool_family`, which `engine_entries` does not include: a
consumer that wants `pool list` adds the family and `pool_entries(host)`.
Called with none, it returns the engine's own subtree, as
`centurion-workflow` uses it. The signature is

```cpp
template <etcli::capacities Caps = tree_capacities, std::same_as<etcli::command_tree<Caps>>... Extra>
[[nodiscard]] consteval auto run_family(Extra... extra) -> etcli::command_tree<Caps>;
```

so each extra command is a `declare_for<Caps>::cmd(...)` in the same profile,
and one may itself have subcommands. The engine's help for the group lists the
engine's commands, then the consumer's. A consumer cannot replace or remove one
of the engine's commands: a name the group already has, an engine command's or
another extra's, makes `etcli::valid` fail, which stops the build wherever the
tree is used (`commands.t.cpp` checks it with `STATIC_CHECK_FALSE`).

The extra commands' handlers are the consumer's, written as for a command of
its own and composed in the same table with `handlers_of`, beside the
family's entries (`run_entries` still binds `run` and the engine's `run`
commands). `run latest` reads no values, so its handler is a plain function,
bound with `handle`:

```cpp
// `run latest`: a command of this binary's in the engine's `run` group. It reads no values of its own, so the handler is
// plain; it opens the same context as the engine's `run` commands.
auto run_latest(cmd::context& invocation) -> cmd::exit_code {
  auto host = runtime::runtime::open(invocation.options_);
  if (!host) {
    invocation.failure_ = std::format("error: {}", host.error().message());
    return cmd::exit_code::failure;
  }
  auto runs = host->workflows().owned_runs_page(invocation.principal_,
                                                store::run_filter{.live_only_ = false, .status_ = std::nullopt}, std::nullopt, 1);
  if (!runs) {
    invocation.failure_ = std::format("error: {}", runs.error().message());
    return cmd::exit_code::failure;
  }
  if (runs->empty()) {
    invocation.failure_ = "error: the principal owns no run";
    return cmd::exit_code::failure;
  }
  invocation.out_ << runs->front().id_ << '\n' << std::flush;
  return cmd::exit_code::ok;
}
```

`run` builds the session, then one handler table from the entries of the
families and of the command, and runs it. `handlers_of<tree>` is checked by
etcli when it compiles: a path that names no command, a command named twice
and a handler that doesn't fit its command each stop the build, and a family
whose subtree the tree lacks does too.

```cpp
auto run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) -> int {
  auto       host  = cmd::session{runtime::runtime_options{}, out, err};
  auto const table = cmd::handlers_of<tree>(etcli::on<"">(cmd::group(host)), cmd::db_entries(host), cmd::bundle_entries(host),
                                            cmd::run_entries(host), etcli::on<"run latest">(cmd::handle(host, &run_latest)),
                                            etcli::on<"tally">(cmd::handle(host, &tally, [](auto const& call) {
                                              return tally_arguments{cmd::field<"--live">(call)};
                                            })));
  return etcli::run(tree, table, etcli::borrowed_arguments::from_process(static_cast<int>(argv.size()), argv.data()),
                    host.run_options());
}
```

`main` passes the process's arguments and streams:

```cpp
auto main(int argc, char** argv) -> int {
  return centurion::engine::example::custom_cli::run(std::span<char const* const>(argv, static_cast<std::size_t>(argc)),
                                                     std::cout, std::cerr);
}
```

A consumer that wants every family passes `engine_entries(session&)` instead
of the families' `*_entries`, and declares the seven `*_family()` subtrees of
`engine_entries`; `centurion-workflow` does, and adds `pool_family` for
`pool list`
([application.cppm](../src/cmds/centurion-workflow/application.cppm)). A
family a binary leaves out is absent from its tree, so its commands and their
options are not in its help and its parser rejects them. A consumer with
commands of its own entirely, such as impulsor's `run`, writes them with
`etcli::on` and the tree alone, and may still compose the families whose
paths it doesn't use.

`session` holds what a program gives its commands once: the runtime
composition, the streams and the `daemon_defaults`. It must outlive the
entries built from it and the run, and is neither copied nor moved.
`session::open(commands::globals_of(call))` gives a command of its own the
same `context` the families get, `session::run_options()` builds the options
for `etcli::run` (the streams as its writers, the process environment for
`--database`'s variable, and the failure hook of [Exit codes](#exit-codes)), and
`etcli::run` returns the exit code and never exits the process.

`tree_defaults` also names `--daemon`'s default (`join` unless the binary
chooses another). `daemon_defaults::command_` is what `auto` starts, a bare
program name resolved next to the running executable first, then on `PATH`,
and empty for the running executable with `serve`; `idle_exit_` is the
daemon's cooldown; and `server_` is the name and version `serve` reports in
`welcome.server` and `auto` requires, the engine's when empty. A binary whose
daemon is another program gives both the same `server_`.

A command may be both a command and the group of longer ones (`serve` and
`serve stop`). A command that only groups others, and the root, answer a
call without a subcommand with a usage error (exit 2) from `commands::group`.
etcli refuses a tree with a command path or an option name declared twice
(`etcli::valid`), and its capacity profile bounds it. The default profile
(`tree_capacities`) holds 40 commands, 8 options and 3 positionals for each,
names and values of 32 characters (`max_name_`: command, option and variable
names, defaults, candidates) and 80 characters of help text (`max_text_`:
summaries and descriptions); the root and the eight families use 35 of the
commands. The two bounds are separate, so a long help text does not widen every
name in the tree. A consumer that needs more room, such as a binary with ten commands
of its own beside every family, declares a profile with the sizes it needs and
passes it to `declare_for`, the families and `global_options`
(`commands.t.cpp` composes every family with two groups of its own in a
profile of 64 commands). Larger profiles make larger types, so the compiler and
the binary pay for room that is not used. A complete
consumer with an activity and a bundle is the
[hello-activity example](../src/examples/hello-activity/README.md).

## Not yet

What the CLI doesn't do yet (`run history --follow`, bundles embedded in a
consumer's binary) is listed with the rest of the engine's unbuilt work in
[use cases](use-cases.md#not-supported-yet).
