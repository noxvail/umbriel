# Maintaining the rolling fork

Keep one permanent checkout on `rolling` for fixes and upstream merges. Use the same checkout for occasional custom releases. The desktop follows the exact commit in its lock file. Pushing to `rolling` leaves that pin unchanged. Keep published commits reachable and never force-push.

## Local fixes

Start from a clean `rolling` checkout. Fetch `origin`, fast-forward with `git merge --ff-only origin/rolling` and review any local commits ahead of the remote. Commit and test the fix, then push with `git push --recurse-submodules=no origin rolling`. Use the deployment steps below when the fix is ready for the desktop.

## Custom releases

Use `vX.Y.Z-custom` when you want a specific upstream release with selected fork improvements. For an existing release, switch branches in the clean checkout with `git switch v1.1.0-custom`. Return to daily development with `git switch rolling`.

For a new release, fetch the exact tag from `upstream` and verify its target. Start a new versioned branch at that commit. Port the applicable fixes and regression tests, checking what the release already contains. Merging the entire rolling branch can pull in later upstream work. Validate the release build before publishing the branch. Keep any release-only fixes available for review on the next rolling update.

## Inspect an upstream update

Use one Bash session from the root of the clean `rolling` checkout. Confirm that `origin` is the fork and `upstream` is the upstream project. Set `manifest` to the last private validation record. An ordinary fix or documentation commit can put the branch ahead of that record. Review the difference before continuing. Stop on a failed guard.

```bash
set -euo pipefail
: "${manifest:?set the path to the previous private manifest}"
wt=$(git rev-parse --show-toplevel)
test "$(git branch --show-current)" = rolling
test -z "$(git status --porcelain --ignore-submodules=none)"
git remote -v
```

```bash
validated=$(jq -er .candidate "$manifest")
base=$(jq -er .upstream "$manifest")
stable=$(jq -er .stable "$manifest")
line=$(jq -er .stable_branch "$manifest")
git fetch --no-tags origin refs/heads/rolling:refs/remotes/origin/rolling "refs/heads/$line:refs/remotes/origin/$line"
git fetch --no-tags upstream refs/heads/main:refs/remotes/upstream/main
git merge --ff-only origin/rolling
old=$(git rev-parse HEAD)
test "$old" = "$(git rev-parse origin/rolling)"
u=$(git rev-parse upstream/main)
git merge-base --is-ancestor "$base" "$validated"
git merge-base --is-ancestor "$validated" "$old"
git merge-base --is-ancestor "$base" "$u"
git log --oneline "$validated..$old"
git log --oneline --left-right --cherry-mark "$stable...origin/$line"
if git show-ref --verify --quiet "refs/heads/$line"; then
  git log --oneline --left-right --cherry-mark "$stable...$line"
fi
git log --oneline "$old..$u"
git diff --stat "$old...$u" -- src umbrielfx nix tests
```

Skip the merge if `git merge-base --is-ancestor "$u" "$old"` succeeds. Skip churn-only updates unless requested. Review stable fixes independently. Check both the compositor and linked wlroots for FIFO and commit-timing ownership. Review defaults, configuration validation, desktop integration and private dependency patches.

## Merge in a disposable worktree

Keep the selected upstream commit fixed throughout the comparison. Save recovery refs before merging. The temporary worktree uses a detached HEAD so no new published branch is needed.

```bash
run="$(date -u +%Y%m%dT%H%M%SZ)-${u:0:12}"
refs=refs/rolling/$run
next="$wt-$run"
test ! -e "$next"
git update-ref "$refs/source" "$old" ""
git update-ref "$refs/base" "$base" ""
git update-ref "$refs/upstream" "$u" ""
git update-ref "$refs/stable" "$(git rev-parse "origin/$line")" ""
git worktree add --detach "$next" "$old"
git -C "$next" merge --no-ff --no-commit "$u" || git -C "$next" rev-parse --verify MERGE_HEAD
git -C "$next" status --short --ignore-submodules=none
```

Resolve conflicts in the candidate and stage the reviewed paths. Inspect overlapping behavior even after a clean merge. Keep regression tests and remove a local workaround only after confirming upstream covers it. Review both the changes to the fork and the remaining differences from upstream. To abandon the pending merge, run `git -C "$next" merge --abort`.

```bash
test "$(git -C "$next" rev-parse MERGE_HEAD)" = "$u"
test -z "$(git -C "$next" ls-files -u)"
git -C "$next" diff --cached --check
git -C "$next" diff --cached --ignore-submodules=none "$old"
git -C "$next" diff --cached --ignore-submodules=none "$u"
```

```bash
git -C "$next" commit -m "chore(rolling): merge upstream main at ${u:0:12}"
merge=$(git -C "$next" rev-parse HEAD)
test "$(git rev-parse "$merge^1")" = "$old"
test "$(git rev-parse "$merge^2")" = "$u"
git update-ref "$refs/merge" "$merge" ""
```

Keep follow-up fixes and experiments in separate commits. Record how each overlapping change was resolved and what evidence supports it. Test independent reversals in disposable clones.

## Verify and hand off

Freeze the candidate before testing. Repeat this step and the affected checks if the code changes.

```bash
tip=$(git -C "$next" rev-parse HEAD)
git merge-base --is-ancestor "$merge" "$tip"
git diff --check "$u" "$tip"
git diff --ignore-submodules=none "$u" "$tip"
git update-ref "$refs/candidate-$tip" "$tip"
```

In the candidate worktree, run `just format` and inspect the diff. Run `just check-deps`, `just test-workflows`, `just test`, `just gpu-test`, `just check` and affected `just check-stress` cases. Use the desktop's patched wlroots. Build the desktop compositor, portal and pacing check from an exact Git revision with a temporary input override. Verify the resolved SHA, executable and linked dependencies. Run the pacing executable outside the sandbox. Confirm the protocol errors, ordered frames, deadlines and both overview modes. Compare failures against the frozen upstream. Keep the original merge, experiments, outputs and raw logs reachable privately.

Run `python3 -B tools/rolling/test_trial.py` for synthetic checks. Build the feedback client in the development shell with `bash tools/rolling/build-client.sh "$dir/feedback"`. Read `python3 tools/rolling/trial.py --help` before using a separate active VT. Use only a trusted foreground client. Log the existing session VT and keep a recovery path. Measure the unchanged daily build again at the end. Require native matched trials and a session smoke test before promotion. Inspect metadata separately from performance. Leave all overrides unset by default.

For a deterministic fixed-refresh probe with a positive render budget, use `--require-majority delayed` when the client submits early enough. Use `--require-majority fallbacks` to exercise the short-slack path. The runner records both counter snapshots in `timing.json` even when the path check fails. Report all attempts and their counters. A few delayed frames in a run dominated by fallbacks cannot establish a latency benefit. With VRR enabled, verify bypasses and zero delayed frames.

## Publish the tested result

Run the following in the original checkout. Use the exact `tip` recorded before verification. If the fork moved during testing, keep both histories, integrate the new work and repeat the affected checks. Never overwrite a busy checkout.

```bash
test "$(git -C "$next" rev-parse HEAD)" = "$tip"
test -z "$(git -C "$next" status --porcelain --ignore-submodules=none)"
test "$(git branch --show-current)" = rolling
test "$(git rev-parse HEAD)" = "$old"
test -z "$(git status --porcelain --ignore-submodules=none)"
git fetch --no-tags origin refs/heads/rolling:refs/remotes/origin/rolling
test "$(git rev-parse origin/rolling)" = "$old"
git merge --ff-only "$tip"
git push --recurse-submodules=no origin rolling
git update-ref "$refs/validated" "$tip" ""
```

Save a new private manifest with `candidate` set to the tested tip, `upstream` to the selected upstream commit, and `stable` and `stable_branch` to the reviewed stable commit and branch. Record the checks, results and outputs. Keep previous validation records. Once the candidate is published and its logs are saved, remove the clean temporary checkout with `git worktree remove "$next"`.

## Deploy separately

The desktop input normally follows `rolling`. To pin a custom release, select its published `vX.Y.Z-custom` branch in the input URL. To return to rolling, select `rolling` again. Run `nix flake update umbriel` only when ready to deploy. Confirm that `nodes.umbriel.locked.rev` in `flake.lock` equals the tested commit and that no unrelated input changed. Verify and build the desktop before an approved switch. To roll back, restore the earlier lock revision and its matching input URL from configuration history. Leave `rolling` intact.
