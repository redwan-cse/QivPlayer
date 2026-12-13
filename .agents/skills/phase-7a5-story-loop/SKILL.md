---
name: phase-7a5-story-loop
description: Execute the next QivPlayer Phase 7A.5 hardening story test first, record evidence bound to the commit, and stop at the defined gates. Use when asked to start, continue or resume Phase 7A.5 work.
---

# Phase 7A.5 story loop

## Before each story

1. Open `docs/plans/phase-7a5/PROGRESS.md`. Pick the first story with status `todo` whose
   dependencies are all `done`. If the next story is `owner`, skip to the next independent story and
   list the skipped one under Blockers.
2. Open only that story in its wave file. Read the files it names in the current source. If an anchor
   moved or a name differs, trust the source and note the difference in `PROGRESS.md`.
3. Set the story to `doing`.

## The story

1. Write the failing test the story describes. Run it. Confirm it fails for the reason the story
   gives, not because of a typo or a missing include. Paste the failing line into `PROGRESS.md`.
2. Make the smallest change that passes. Follow the surrounding code's style and error handling.
3. Run the story's verify commands, then the wave's regression commands.
4. Read your own diff against the story's done-when list. Anything not covered is not done.
5. Commit with `type(scope): subject` and `Refs #N`.

## After each story

1. Update the story row in `PROGRESS.md`: status, commit, commands run, results, anything not run
   and why.
2. Push the wave branch. Check the checks on the head commit:
   `gh pr checks <number>` or `gh run list --branch <branch> --limit 5`.
3. If CI fails, that is the next piece of work. Reproduce, add a regression test, fix.

## At the end of a wave

1. Run the wave gate in the wave file, on the wave head.
2. If the wave changed anything under `guest/` or `common/`, the Android image must be rebuilt
   before the hardware gates mean anything. If you cannot rebuild, stop and hand over the commands.
3. Open or update the wave pull request as a draft. Put the evidence table in the description.
4. Stop. Report: branch, head commit, stories done with evidence, what is blocked, and the one thing
   you need. Do not start the next wave's pull request until the owner answers. You may keep working
   on the next wave's branch, cut from this wave's head, while you wait.

## Stop conditions

- A story or decision marked `owner`.
- Keys, certificates, legal text, repository settings, scheduled-task registration.
- An image rebuild or hardware gate that your environment cannot run.
- Three failed hypotheses on one failure.
- A contradiction between plan and source that changes a design decision.

## Evidence line format

`<story id> | <commit> | <command> | <result> | <where the log is>`
