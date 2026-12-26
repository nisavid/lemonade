# Reviewing upstream-sync pull requests

These rules apply only to a pull request that merges upstream (`lemonade-sdk/lemonade`) into this fork. Review every other pull request as usual.

The full policy is the section "Review findings in sync PRs" in `docs/agents/fork-stewardship.md`. A sync carries the merge, repairs of what the merge broke, and any fix that the fork owner wants before the merge. Other bugs in the code that it brings are fixed in their own pull requests. The description lists them under "What is left", and lists what the fork loses under "Breaking Changes".

Report every problem you find, as usual. Then decide whether it counts against the sync, in the confidence score too.

It counts when any of these is true:

- The merge broke it: the two sides do not fit together, or a conflict was resolved wrongly. The one exception is a bug that the description lists as broken by the merge, with a ticket, and says that the fork owner allowed to be fixed after the merge.
- Something that works on `main` stops working because upstream changed or dropped it, and the description does not say that the fork owner accepted that loss.
- It is a security or data-loss problem, and the description does not say that the fork owner decided on it.
- The description does not list it, lists it under a kind that asks less of the merge than the right one, or gives no ticket where the kind needs one.
- The description says that the fork owner wants it fixed before the merge, and the sync does not fix it.

Otherwise it does not count. The description then lists it as one of these:

- **Broken by the merge:** a bug that the fork owner allowed by name to be fixed after the merge, with a ticket.
- **Lost from `main`:** a loss that the fork owner accepted by name.
- **New with upstream:** a bug in something that `main` does not have, with a ticket.
- **Already on `main`:** a bug that the sync only brought to light, with a ticket.

The description is the author's account of what the fork owner decided, and you cannot check it. Where you rely on it, say so in your summary.

When a problem is not listed, say which kind you think it is, so that it can be fixed or listed.

If the description says that a security finding is held privately and that the fork owner decided on it, it gives no kind or ticket for it. You then cannot tell whether a security problem that is not listed is the one held privately. Report it, say that you cannot tell, and count it until the description says that the fork owner decided on the problem that you reported. In any report of a security problem, name the file and the kind of weakness, but leave out how to exploit it.
