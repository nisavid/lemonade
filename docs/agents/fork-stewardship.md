# Fork Stewardship

This repo is a fork of upstream Lemonade. Agents should treat upstream as the source of product truth and this fork as the default destination for local work.

## Current Policy

- Upstream project: `lemonade-sdk/lemonade`
- Fork origin: `nisavid/lemonade`
- Product site: <https://lemonade-server.ai/>
- Upstream docs: <https://lemonade-server.ai/docs/>
- Default change target: fork origin only

Do not open upstream pull requests, create upstream issues, or shape work as upstream-bound unless the user explicitly says upstream is in scope.

## Authority Order

Use this order when sources disagree:

1. Explicit user direction for this fork.
2. Current upstream source, website, docs, release notes, and maintainer-authored contribution guidance.
3. Fork-local `AGENTS.md`, `CONTEXT.md`, and `docs/agents/`.
4. Inferences from source structure and tests.
5. Prior agent notes, only after checking that they still match current upstream and local files.

When an inference matters, label it as an inference. Do not present inferred architecture intent as upstream-stated fact.

## Before Specs, Plans, or Implementation

For any non-trivial change:

1. Read `AGENTS.md`, `CONTEXT.md`, `docs/agents/domain.md`, and `docs/agents/research-map.md`.
2. Identify the relevant upstream docs and source paths.
3. Verify current upstream state when drift could affect the task.
4. Record durable discoveries in the narrowest useful place:
   - `CONTEXT.md` for stable vocabulary and relationships.
   - `docs/agents/research-map.md` for source maps and scout routes.
   - `docs/agents/fork-stewardship.md` for fork operating policy.
   - `AGENTS.md` for always-loaded, high-impact rules.

Prefer short entries that tell future agents where to look and which false assumptions to avoid.

## Fork Sync and Upstream History

Preserve upstream commit identity when bringing upstream changes into this fork. Patch-equivalent content is not enough if upstream ancestry is lost.

### Upstream tracking refs

- `upstream` fetches from `https://github.com/lemonade-sdk/lemonade.git`; its push URL is disabled.
- `upstream-main` tracks `upstream/main` and is mirrored to `origin/upstream-main` for proactive upstream scouting.
- `origin/upstream-stable` marks this fork's chosen stable upstream release baseline; local `upstream-stable` tracks it for baseline maintenance.

Use `.agents/skills/working-with-upstream-refs/SKILL.md` for upstream commit work, upstream release tags, branch comparisons, fork sync baselines, or repo-specific inputs to `syncing-forks-with-upstream`.

For stable-baseline sync work:

```bash
git fetch origin
git merge-base --is-ancestor origin/upstream-stable HEAD
```

When using `syncing-forks-with-upstream` in this repo, `origin/upstream-stable` is the default upstream baseline. Use `upstream/main` only when the user explicitly asks for unreleased upstream `main`.

For user-requested upstream `main` sync work:

```bash
git merge-base --is-ancestor upstream/main HEAD
```

When syncing contribution guidance or templates, preserve the fork’s [AI content policy](../dev/ai-content-policy.md). Agents may write issues, pull requests, and reviews for `nisavid/lemonade`. Upstream’s authorship rules apply to submissions to `lemonade-sdk/lemonade` and its community channels.

This fork preserves legacy `LEMONADE_*` configuration environment migration as
an active compatibility contract. Keep `ConfigFile::migrate_from_env()` and
`test/server_env_vars.py` working when syncing upstream release changes around
runtime configuration.

Avoid rebase, force-push, `gh repo sync --force`, and other history-replacing flows unless the user explicitly requests that behavior.

### Review findings in sync PRs

An upstream-sync pull request carries only the merge and repairs of what the merge broke, plus any fix that the fork owner wants before the merge. Every other fix goes in its own pull request.

Sort every finding before the merge. Someone who did not write the sync tests it on `main`, upstream, and the sync, decides whether it is valid, and picks its kind. If a finding was only read and not tested, the description says so.

| Kind | What it means | What the merge needs | Where the fix goes |
|---|---|---|---|
| Broken by the merge | The two sides do not fit together, or a conflict was resolved wrongly. | The fix, or the fork owner's permission by name to fix it after the merge, with a ticket and a line in the description. | The sync itself. With that permission, its own pull request after the sync. |
| Lost from `main` | Something that works on `main` stops working because upstream changed or dropped it. | The fork owner accepts that loss by name, or the fix. | The sync itself if the fork owner wants it back before the merge. Otherwise its own pull request after the sync, unless the loss is accepted for good. |
| New with upstream | A bug in something that `main` does not have. | A ticket, and a line in the description. | Its own pull request after the sync, unless the fork owner wants it before the merge. |
| Already on `main` | The sync only brought the bug to light. | A ticket, and a line in the description. | Its own pull request, before or after the sync. |

- Where two kinds fit, or a test does not settle a reviewer's disagreement about the kind, the higher row applies unless the fork owner decides otherwise.
- A security or data-loss finding of any kind needs the fork owner's decision before the merge, unless the sync fixes it. Until the fix is in, keep details that would help an attacker out of public text, and track the finding in a private record that the fork owner can open. The description then says only that a finding is held privately and that the fork owner decided on it. If a reviewer publicly reports a security problem that the description does not list, ask the fork owner about it. The description then lists that report like any other finding and says that they decided on it, without saying whether it is the finding held privately.
- List every other finding that the sync leaves open in a "What is left" section of the description, with its kind and its ticket. Where the fork owner wants one fixed before the merge, say so there. Leave a bug that the merge broke open only if the fork owner allowed that bug by name to be fixed after the merge. If the description lists it, say there that they did. List each loss under "Breaking Changes", and say that the fork owner accepted it.
- Reviewers check that the merge broke nothing except what the fork owner allowed to be fixed after the merge, that every finding is listed as described here, and that the fork owner decided what is theirs to decide (checked against the fork owner's own answer, not only the description). An open bug does not count against the sync once it is listed that way and what the merge needs for it is done, including any fix that the fork owner wants before the merge.
- Before a release or an installation that contains the sync, the agent that prepares it names the sync's bugs that are still open to whoever approves it. It looks up the findings held privately in their private record, not in the description, and names those in private. If it cannot read that record, it asks the fork owner.
- For a bug in unchanged upstream code, once it is sorted and its fix goes in a later pull request, say that it is out of scope for the sync and tracked as a `nisavid/lemonade` follow-up. Never say it "belongs upstream" or call it an "upstream follow-up". When you ask a review bot to file the issue, ask for it in `nisavid/lemonade` with no upstream-coordination steps. Report upstream only when the fork owner asks.

`.greptile/rules.md` tells Greptile how to review a sync under these rules. Change the two together.

## Fork CI Guards

- Every job that publishes, pushes branches, opens pull requests, or reaches into another repository carries a job-level `github.repository == 'lemonade-sdk/lemonade'` guard, alone or ANDed into its existing `if`. Guard each such job that an upstream sync brings in.
- Tags are never pushed to the fork, and a tag ruleset enforces it (#180).
- A job may stay unguarded when a guarded job it needs keeps it from running on the fork: Launchpad PPA's `package-arm64` and `upgrade-test` sit behind `prepare-matrix`, and `benchmark-regression.yml`'s `bench` sits behind `setup`.
- Self-hosted `lemon-prod` and `devlab-dispatch` jobs that only test, validate or check runner health stay unguarded on purpose: `cpp_server_build_test_release.yml`'s `test-exe-inference`, `test-deb-inference`, `test-container-backends` and `test-exe-devlab-backends`, the `validate` jobs in `validate_llamacpp.yml`, `validate_sdcpp.yml` and `validate_vllm.yml`, `validate_llamacpp.yml`'s `validate-linux`, and `runner_heartbeat.yml`. On the fork they queue until GitHub cancels them, which is an accepted CI exception.
- `linux_distro_builds.yml` is a fork divergence. Upstream deleted it in lemonade-sdk/lemonade#3524; the fork keeps an Arch-only build as a blocking part of its CI bar. Rerun it, or record a waiver, only for failures clearly caused by the `archlinux:latest` image or its mirrors.
- `tools/version.py` derives the version from git at configure time. Dev and CI builds keep upstream's `YYYY.WW.0~N.hash8` string; packagers that build outside a git checkout write a `.version` file instead.

## Documentation Shape

Keep documentation progressive:

- Put always-needed operating rules in `AGENTS.md`.
- Put vocabulary in `CONTEXT.md`.
- Put source maps and research routes in `docs/agents/research-map.md`.
- Link to upstream docs instead of copying them.
- Capture likely mistakes and non-obvious source relationships.

Do not create large fork-local rewrites of upstream user docs unless the task is explicitly to author fork-specific user documentation.

## Role Boundary

The fork owner supplies intent, taste, UX feedback, pragmatic judgment, engineering management, and architectural discretion. Agents are responsible for source reading, architecture inference, validation, and making implementation-ready artifacts that respect upstream intent.
