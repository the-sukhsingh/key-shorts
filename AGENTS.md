# Project rules

## Committing

- After finishing the edits for a task (before sending the final response), commit all changes.
- Commit in small batches of **2–3 files per commit**, grouped by logical concern
  (e.g. build files together, a feature's header with its ids, docs together).
  A single very large file may be committed on its own.
- Verify the build is warning-free (`.\build.ps1`) and `--self-test` passes before committing.
- Write a clear conventional-style subject per batch (`feat(scope): ...`, `fix(scope): ...`, `docs: ...`).
- Do the edits first; do the commits at the end of the response, then report the commit list.
