# Agent workflow

A clean clone of kumicare/kumi-edge is sufficient. Use gh CLI with the maintainer-approved account, repo-scoped contents and issues write access plus pull request write access. Use separate checkouts. Keep credentials out of chat. A read-only worker must request a claim from the maintainer before editing.

## Claim first

1. Read AGENTS.md, [roadmap](ROADMAP.md) and [tests](TESTING.md). Run `gh issue list -R kumicare/kumi-edge --label state:ready --label cloud`. Only issues of the milestone in `scripts/milestone.txt` can be claimed. Check dependencies, scope, active PRs and blockers. Never take a task with an assignee, branch, session or overlapping path. No ready task means stop.
2. From a clean updated main run `python3 scripts/agent.py claim 4 dot` with the actual number and one of codex, claude, dot, grok, gemini. Alternatively use **Actions → Claim Phase 0 issue** on main. Do not run both. A unique session is printed. A successful run creates the remote branch, assigns yoooche and writes the agent label and Owner line. If the command fails, do not edit, adopt another session or delete the branch. A reservation without metadata needs human reconciliation.
3. Verify the exact Owner in the issue against your successful command or run. Fetch the branch and use a clean checkout. Example for #4:
```sh
git fetch origin agent/4
git switch --track origin/agent/4
gh issue edit 4 --remove-label state:claimed --add-label state:in-progress
```
4. Commit a small reviewable change, push and immediately open a draft PR against main using the template. Use `Closes #4` and copy the exact `Owner: dot-UUID` line. Branch name must be `agent/4`. Only edit paths on the Scope line (space-separated globs, * includes subdirectories). CI checks changed and renamed paths. Ask the maintainer about shared files before editing.
5. Check ownership before every editing session and push. Every 30–60 minutes and before stopping, push safe checkpoints and post a short **issue** comment with SHA, tests, unpushed work, blockers and next step. No force pushes, no auto-merge, no direct main updates. If ready, mark the PR ready for review and replace the in-progress label with state:review. Only the human merges.

## Gemini in Herdr

Use `gemini` for GitHub claims and reviews, including when the executable is
`agy`. The Herdr target is `kumi-gemini`. Start it in its own clean worktree
with `--mode accept-edits --sandbox`. Keep terminal permission prompts enabled.
Before each assignment, verify the target, checkout and current GitHub owner.
Use the same branch, checkpoint and human merge rules as every other worker.

## Recovery

- State progression: backlog → ready → claimed → in-progress → review → closed. Use state:blocked or state:handoff when paused. The hourly maintenance run marks claimed/in-progress issues stale after four hours without issue updates. Comments by others can delay the reminder. It never releases branches. On dependency completion it promotes eligible cloud issues. The maintainer can dispatch the queue manually.
- On interruption, inspect the branch, draft PR and latest issue note. Unpushed edits are unavailable on a different machine. Never reset another checkout. If the session cannot resume, the human must stop the old worker, review any local changes, save the last good SHA and authorize transfer on the same branch. Replace Owner with a new agent-UUID, update agent label, PR body and state, clear stale, rerun CI. Do not reuse a closed issue. For a failed reservation, confirm branch provenance before repairing metadata.
- A public session ID is not a password. Anyone with the same account can impersonate another session. Use only trusted workers and keep approval/merge in human hands. Never paste personal credentials into the repo or prompts.

Cross-agent reviewers follow [REVIEW.md](REVIEW.md). The author fixes defects, then requests a fresh reservation for the new SHA.
