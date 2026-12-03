# human-approval

A run that builds, asks a person whether to deploy, and deploys or stops on
the answer. The question is answered by a second caller, with a runtime of
its own on the same database, while the host's scheduler keeps running. This
is shape S9 in [docs/use-cases.md](../../../docs/use-cases.md): Centurion's
open-question escalation.

```sh
make build
build/debug/bin/human-approval ha.db           # asked: Deploy app-1.4.0.tar?  answered: approve
                                               # {"artifact":"app-1.4.0.tar","at":"staging","status":"deployed"}
build/debug/bin/human-approval ha2.db reject   # {"artifact":"app-1.4.0.tar","status":"rejected"}
```

## The script

[deploy.lua](deploy.lua) calls `workflow.interact(key, spec)` with an
`approval` spec. The run records the question and waits in `waiting_user`,
holding nothing: no thread, no lease, no timer. It could wait for a week, or
across restarts. When an answer commits, the run becomes runnable again, and
`workflow.interact` returns the answer as JSON text, which the script
decodes.

## The approver

`answer_question` in [approval.cpp](approval.cpp) is what another process
would do:

1. Open a runtime of its own on the database. The host's runtime belongs to
   its scheduler's thread while it runs, so a second caller never borrows
   it.
2. `support::pending_interactions(caller, "local")` lists the questions of
   runs that principal owns.
3. `support::answer_interaction(caller, "local", id, "approve")` commits the
   answer.

Both helpers in [support](../support/support.cppm) are thin wrappers over
`interaction_repository::page` and `answer`: the answer is a canonical JSON
string with its SHA-256, under a request key scoped to the principal.

A principal that doesn't own the run sees none of its questions, and its
answer is refused; the third test shows both. `centurion-workflow` has no
command to answer a question yet; see the gap table in the use-case
document.
