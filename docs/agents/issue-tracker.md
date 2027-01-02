# Issue tracker: GitHub

Issues and PRDs for this repo live in GitHub Issues for `nisavid/lemonade`. Use the `gh` CLI for issue operations.

This is the fork's issue tracker. Create or update upstream `lemonade-sdk/lemonade` issues only when the user explicitly says upstream issue work is in scope.

## Conventions

- **Read an issue**: `gh issue view <number> --repo nisavid/lemonade --comments`
- **List issues**: `gh issue list --repo nisavid/lemonade --state open --json number,title,body,labels,comments`
- **Apply a label**: `gh issue edit <number> --repo nisavid/lemonade --add-label "..."`
- **Remove a label**: `gh issue edit <number> --repo nisavid/lemonade --remove-label "..."`

To create, comment on, or close an issue, see [Pass issue text through a file](#pass-issue-text-through-a-file).

When a skill needs filtered issue data, prefer `--json` plus `--jq` over parsing human-formatted output.

## Linear statuses

The status says what is true now. Set it from the facts, not from what the plan was.

The first row that fits decides.

| What is true | Status |
| --- | --- |
| It is finished | Done |
| It won't be done | Canceled |
| It is a map (labeled `wayfinder:map`) and has child issues | In Progress while a child is In Progress or In Review, otherwise Backlog |
| It is on hold | Backlog, with a note |
| The pull request whose merge will finish it is open and ready for review, not a draft | In Review, until the merge |
| Somebody has it and is working on it, or is waiting briefly to go on | In Progress |
| Nobody has assessed it yet | Triage |
| It can't start or go on | Backlog, with a note if it was started |
| Anything else: it can be started | Todo |

**Where to set it.** Set the status in Linear on the issue whose GitHub attachment is exactly this issue's URL. Without access to Linear, leave the status as it is and report the change that is due.

**Assessing an issue takes it out of Triage.** When you label an issue as ready, set Todo in the same step, or Backlog if something blocks it. An issue waiting for information goes to Backlog too.

**Close an issue labeled `wontfix` as not planned,** and then check that it reads Canceled. If it reads Done, set it to Canceled.

**When your work has to wait,** write a comment that says what it waits for. If another issue blocks it, set the blocking link. If you can go on with another part, or the wait is short and you will go on yourself, keep the issue. Put it down if the work has stood still or will stand still for more than seven days, or if you won't go on and nobody takes it over from you. To put it down, say in the comment what is done, where it is, and what has to happen before the work goes on. Take your name off it. Then set the status from the table again. That is usually Backlog, but a ready pull request whose merge will finish the issue keeps it In Review, and a map follows its own row.

**A hold always puts the issue down,** with its note. If you put the issue down and its ready pull request is waiting for anything other than a review or the merge, give the issue a hold, or turn the pull request back to draft.

**When the last blocker is gone,** read the comment about the wait, and then set the status from the table. Don't count on an issue to move by itself.

**Read it back.** After each change, read the issue in both GitHub and Linear.

**Hold notes.** A hold note gives the date, the owner, the reason, and what ends the hold. Write it before moving the issue to Backlog. A map on hold still gets its hold note, and its status follows the map row.

**Assessed issues.** An issue with a recorded intake counts as assessed even without a label.

[Provingkit's tracker page](https://github.com/nisavid/provingkit/blob/main/docs/agents/issue-tracker.md) explains these status rules. Where the two pages differ, this repository's page decides. Its claim lines and leases apply only in a repository whose own tracker page carries them.

### Pass issue text through a file

Write every title, body, and comment with your file tool, each to a new file at a path you choose in a folder of your own (`mktemp -d` makes one). Give the command only that path, never the text itself, and keep double quotes around `$(cat <file>)`. Write out the file's full path, in quotes if it has a space, and check that the file exists before you run the command. With `gh api`, pass a text field only as `-F <field>=@<file>`. This rule covers issues and pull requests, including `gh` commands without an example below.

- **Create an issue:** `gh issue create --repo nisavid/lemonade --title "$(cat <title-file>)" --body-file <body-file>`
- **Comment on an issue:** `gh issue comment <number> --repo nisavid/lemonade --body-file <file>`
- **Close an issue:** post the explanation with `gh issue comment <number> --repo nisavid/lemonade --body-file <file>`, then run `gh issue close <number> --repo nisavid/lemonade`, or `gh issue close <number> --repo nisavid/lemonade --reason "not planned"` to close as not planned. On an already-closed issue, `gh issue close --comment` drops the comment and still exits 0.
- **Resolve a Wayfinder ticket:** `gh issue comment <number> --repo nisavid/lemonade --body-file <answer-file>`, then run `gh issue close <number> --repo nisavid/lemonade`, then append a context pointer (gist and link) to the map's Decisions-so-far.

## Wayfinding operations

A Wayfinder launcher is an ordinary issue labelled `question`. It becomes a map only when a charting session defines the destination and replaces the launcher with, or links it to, a canonical map labelled `wayfinder:map`.

Use these labels for map artifacts:

| Artifact | Label |
| --- | --- |
| Canonical map | `wayfinder:map` |
| AFK research ticket | `wayfinder:research` |
| HITL prototype ticket | `wayfinder:prototype` |
| HITL grilling ticket | `wayfinder:grilling` |
| Decision-unblocking task | `wayfinder:task` |

Create the map and every currently specifiable ticket first. Wire relationships only after every issue has a GitHub database id.

### Parent and child issues

Use GitHub's native sub-issue relationship. Fetch the child issue's database id, then attach it to the map:

```bash
child_id="$(gh api repos/nisavid/lemonade/issues/<ticket-number> --jq .id)"
gh api repos/nisavid/lemonade/issues/<map-number>/sub_issues \
  -X POST \
  -F sub_issue_id="$child_id"
```

List a map's children with:

```bash
gh api --paginate repos/nisavid/lemonade/issues/<map-number>/sub_issues
```

### Blocking relationships

Use GitHub's native issue-dependency relationship. The endpoint names the blocked issue; `issue_id` names the blocker:

```bash
blocker_id="$(gh api repos/nisavid/lemonade/issues/<blocker-number> --jq .id)"
gh api repos/nisavid/lemonade/issues/<blocked-number>/dependencies/blocked_by \
  -X POST \
  -F issue_id="$blocker_id"
```

List an issue's blockers with:

```bash
gh api --paginate repos/nisavid/lemonade/issues/<issue-number>/dependencies/blocked_by
```

An open child is on the frontier only when it is unassigned and has no open blocker in its `blocked_by` response. Closed dependencies remain useful graph history but do not block the frontier. Claim a frontier ticket before working it:

```bash
gh issue edit <ticket-number> --repo nisavid/lemonade --add-assignee @me
```

Resolve one non-research ticket per session. Post the answer as a resolution comment, close the ticket, and append one linked summary bullet to the map's **Decisions so far** section. Refer to maps and tickets by linked title in human-facing prose; numbers are only operational identifiers.

GitHub documents the underlying [sub-issue](https://docs.github.com/en/rest/issues/sub-issues) and [issue-dependency](https://docs.github.com/en/rest/issues/issue-dependencies) APIs.

## When a skill says "publish to the issue tracker"

Create a GitHub issue in `nisavid/lemonade`.

## When a skill says "fetch the relevant ticket"

Run `gh issue view <number> --repo nisavid/lemonade --comments`.

## Pull request review automation

When a review bot excludes bot-authored pull requests, first test whether the
exclusion is tied to the pull request author or only to the bot-authored commits:
push the agent-authored correction to the existing pull request branch, refresh
the review state, and check whether the bot reviews the updated diff. If the
pull request remains excluded after agent-authored changes land, create a
replacement fork-local branch and pull request with the same intended dependency
update, then close the excluded bot-authored pull request after the replacement
merges.
