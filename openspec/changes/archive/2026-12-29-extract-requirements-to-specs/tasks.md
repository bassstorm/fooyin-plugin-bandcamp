# Tasks

## 1. Rewrite AGENTS.md to delegate behavior

Applies: design decision 4 (delegation without becoming an index) and decision 2 (distillation lens governs audit judgment). Behavior owners: the `bandcamp-resolution`, `bandcamp-track-lifecycle`, `bandcamp-host-integration`, and `bandcamp-diagnostics` deltas.

- [x] 1.1 `AGENTS.md` ends the rewrite containing exactly what design decision 4 retains — the domain-invariant and logging sections are gone; verify via `git diff` that only those sections were removed and the kept content is otherwise untouched
- [x] 1.2 `AGENTS.md`'s only trace of the specs is the brief spec-first development note from the proposal (design decision 4); verify the note mentions the custom preset and prefers the OpenSpec workflow, and contains no pointer to the specs directory
- [x] 1.3 Every section of the pre-rewrite `AGENTS.md` is owned by a spec requirement in the four deltas or retained in the rewritten guidance (design risk 1); verify section-by-section that no behavioral restatement remains in `AGENTS.md` and no engineering guidance is lost
