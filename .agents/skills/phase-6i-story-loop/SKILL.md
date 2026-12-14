---
name: phase-6i-story-loop
description: Execute the next QivPlayer Phase 6I story (GPU tiers v2 and device catalog) test first, record evidence bound to the commit, and stop at the three owner gates. Use when asked to start, continue or resume Phase 6I work.
---

# Phase 6I story loop

## Before each story

1. Open `docs/plans/phase-6i/PROGRESS.md`. Take the first story with status `todo` whose
   dependencies are `done`. The order is fixed. Do not skip ahead past a gate.
2. Open that story in `docs/plans/phase-6i/STORIES.md`. Read the files it names in the current
   source. If an anchor moved, follow the source and note it in `PROGRESS.md`. If a rule, a value
   or a gate would change, stop and report.
3. Set the story to `doing`.

## The story

1. Write the failing tests the story lists. For a function that does not exist yet, add its
   declaration and the stub the story names, so the test fails on its assertion and not on a
   missing symbol. Run the tests. Paste the first failing line into `PROGRESS.md`.
2. Make the smallest change that passes. Follow the surrounding code's style and error handling.
3. Run the story's verify commands, then the phase regression commands from the plan.
4. Read your own diff against the story's done-when list. Anything not covered is not done.
   Anything in the diff that the story does not ask for comes out.
5. Commit with `type(scope): subject` and `Refs #11`.

## After each story

1. Update the story row in `PROGRESS.md`: status, commit, commands, results, anything not run and
   why. Add a row to "Changed expectations" for every existing assertion you changed.
2. Push the branch. When the hosted run for that commit has finished, record it:
   `gh run list --branch feat/phase-6i-gpu-catalog-v2 --limit 5`.
3. If CI fails, that is the next piece of work. Reproduce, fix, and say what was wrong.

## Gates

- G2, after 6I.6: stop. Report and wait for the owner's go for the exact head commit.
- 6I.8: the UI acceptance is the owner's. Give the command and the checklist, then wait for the
  words "UI accepted" or a list of problems. Silence is not acceptance.
- G3, after 6I.9: stop. The owner reviews and merges.

## Stop conditions

- A gate above.
- A `qivplayer.exe` is running when a hardware step is due.
- The image build fails, or a candidate directory already exists.
- A hardware filter fails. Record it, finish the other filters, report. Do not fix product code
  after the gate started without telling the owner: a fix makes the gate evidence stale.
- A changed expectation that is neither rule A nor rule B.
- Three failed hypotheses on one failure.
- The plan and the source disagree about a rule, a value or a gate.

## Evidence line format

`<story id> | <commit> | <command> | <result> | <where the log is>`
