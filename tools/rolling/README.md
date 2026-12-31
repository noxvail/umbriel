# Maintaining the rolling fork

Keep the release checkout and the deployed pin separate. Record full commits in a private manifest outside Git. Run these Bash snippets from the clean rolling worktree. First confirm both fetch URLs, the previous validated tip (or explicitly selected first candidate), and the recorded stable tip. Stop on any failed check.

## Inspect a refresh

```bash
set -euo pipefail
: "${manifest:?absolute path to the previous private manifest}"
old=$(jq -er .candidate "$manifest")
base=$(jq -er .upstream "$manifest")
stable=$(jq -er .stable "$manifest")
line=$(jq -er .stable_branch "$manifest")
wt=$(git rev-parse --show-toplevel)
test "$(git branch --show-current)" = rolling
test "$(git rev-parse HEAD)" = "$old"
test -z "$(git status --porcelain --ignore-submodules=none)"
git merge-base --is-ancestor "$base" "$old"
git remote -v
git fetch --no-tags upstream refs/heads/main:refs/remotes/upstream/main
git fetch --no-tags origin "refs/heads/$line:refs/remotes/origin/$line"
u=$(git rev-parse upstream/main)
git merge-base --is-ancestor "$base" "$u"
git log --oneline "$base..$u"
git diff --stat "$base" "$u" -- src umbrielfx nix tests
git log -i --oneline --extended-regexp --grep='game|frame|pace|present|sync|drm|cursor|output|display|color|capture|portal|ipc|scratchpad|shell|layer|crash|leak|hang|fix' "$base..$u"
git log --oneline --left-right --cherry-mark "$stable...origin/$line"
git log --oneline --left-right --cherry-mark "$stable...$line"
```

Skip churn-only refreshes unless requested. Inspect new stable work independently. Check both compositor and linked wlroots for FIFO and commit-timing ownership. Revisit PRs and defaults. Review config validation, desktop integration, private dependency patches, and user-visible behavior before dropping any local code.

## Prepare a disposable candidate

```bash
run="$(date -u +%Y%m%dT%H%M%SZ)-${u:0:12}"
refs=refs/rolling/$run
next="$wt-$run"
branch=rolling-$run
test ! -e "$next"
git update-ref "$refs/source" "$old" ""
git update-ref "$refs/base" "$base" ""
git update-ref "$refs/upstream" "$u" ""
git update-ref "$refs/stable" "$(git rev-parse "origin/$line")" ""
git worktree add -b "$branch" "$next" "$old"
git -C "$next" log --oneline --merges "$base..$old"
git -C "$next" cherry "$u" "$old" "$base"
```

For a linear reviewed stack use `git -C "$next" rebase -i --onto "$u" "$base"`. Inspect any merges before choosing how to preserve them. Port changed behavior into the current owners and keep the regression tests. Record old and new SHAs, counterpart, evidence and decision for each patch. Keep experiments in separate commits. Test independent reverts in disposable clones.

```bash
tip=$(git -C "$next" rev-parse HEAD)
git merge-base --is-ancestor "$u" "$tip"
git range-diff "$base..$old" "$u..$tip"
git diff --check "$u" "$tip"
git diff --ignore-submodules=none "$u" "$tip"
git update-ref "$refs/candidate" "$tip" ""
```

## Verify and hand off

Run `just format` and inspect the diff. Run `just check-deps`, `just test-workflows`, `just test`, `just gpu-test`, `just check` and affected `just check-stress` cases. Use the desktop's patched wlroots. Build the desktop compositor, portal and pacing check from an exact Git revision with a temporary input override. Verify the resolved SHA, executable and linked dependencies. Run the pacing executable outside the sandbox. Confirm the protocol errors, ordered frames, deadlines and both overview modes. Compare failures against the frozen upstream. Keep the plain rebase, experiments, outputs and raw logs reachable privately.

Run `python3 -B tools/rolling/test_trial.py` for synthetic checks. Build the feedback client in the development shell with `bash tools/rolling/build-client.sh "$dir/feedback"`. Read `python3 tools/rolling/trial.py --help` before using a separate active VT. Use only a trusted foreground client. Log the existing session VT and keep a recovery path. Measure the unchanged daily build again at the end. Require native matched trials and a session smoke test before promotion. Inspect metadata separately from performance. Leave all overrides unset by default.

For a deterministic fixed-refresh probe with a positive render budget, use `--require-majority delayed` when the client submits early enough. Use `--require-majority fallbacks` to exercise the short-slack path. The runner records both counter snapshots in `timing.json` even when the path check fails. Report all attempts and their counters. A few delayed frames in a run dominated by fallbacks cannot establish a latency benefit. With VRR enabled, verify bypasses and zero delayed frames.

Keep the candidate alongside any busy checkout. When the owner has released the rolling worktree and the candidate has passed, use the original shell variables and recheck both tips. Git will refuse to move a branch checked out elsewhere.

```bash
test "$(git -C "$next" rev-parse HEAD)" = "$tip"
test -z "$(git -C "$next" status --porcelain --ignore-submodules=none)"
test "$(git -C "$wt" branch --show-current)" = rolling
test "$(git -C "$wt" rev-parse HEAD)" = "$old"
test -z "$(git -C "$wt" status --porcelain --ignore-submodules=none)"
git -C "$wt" switch --detach "$old"
if git worktree list --porcelain | grep -Fx 'branch refs/heads/rolling'; then exit 1; fi
git update-ref refs/heads/rolling "$tip" "$old"
git -C "$wt" switch rolling
git update-ref "$refs/validated" "$tip" ""
```

On a failed guard, inspect the worktrees and retain both refs. Record the new base, stable tip, candidate, checks, results and outputs externally. Keep previous validated refs. Publish only an explicitly approved immutable revision and pin its full SHA. Never schedule rebases or deployments.
