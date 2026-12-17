<!--
Write for a reviewer who knows the engine but has not seen your work. Answer
each question in plain language, from the diff and what you checked. Remove
these prompts before submitting.
-->

Issue: #N (if any)

## What changed, and why?

<!--
Summarize what changed and who or what it affects. Explain the problem or
need, and why this approach addresses it.
-->

## How did this work before, and how does it work now?

<!--
Walk through one concrete example or flow before and after the change.
Include important edge cases or trade-offs. For a new capability, say what was
unavailable before. Use a fenced mermaid block when a diagram would help.
-->

## Compatibility

<!--
What breaks or must migrate for a consumer, a stored database or a pinned
engine version, and how. Write "None" when nothing does.
-->

## Documents

<!--
List the documents this pull request updates. If none needed to change, say
why.
-->

## Security

<!--
What the change does to a boundary, a secret or an untrusted input. Write
"None" when it touches none.
-->

## Verification

<!--
How did you verify this change? Name the commands or steps you ran and the
result. Describe the behaviour each new or updated test checks, and anything
the tests still leave uncovered.
-->

## Checklist

- [ ] `make test-all` passes (unit tests, test discovery, format check, documentation lint)
- [ ] `make test PRESET=asan` passes
- [ ] Every commit is signed off (`git commit -s`) and has a Conventional Commits subject
- [ ] A bug fix starts with a `Red test:` commit
- [ ] A schema change adds a reversible migration pair and updates `docs/schema.md` and `docs/data-model.md`
- [ ] Docs describing the changed code are updated in this pull request
