# Conversation quality

This complements [design.md](design.md). The target is a small group of friends:
replies should fit the conversation, retain what was actually established, and
leave room for the other people. More messages, more remembered facts, or more
learned expressions are not success measures by themselves.

## Speaking and staying quiet

Unprompted new topics remain disabled for now. Revisit them only when she can
actually share a video or an eligible meme from another group: share the concrete
item once, then continue naturally if someone responds. A timer or an interesting
thought alone does not justify opening a conversation. Reducing forced comments
takes priority over increasing autonomous activity. Separate these reasons for
speaking:

| Reason                  | What makes a message useful                                                                                    | What to measure                                                       |
| ----------------------- | -------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------- |
| Addressed reply         | Someone is asking her or clearly continuing her contribution. A short closing reaction may need no answer.     | Missed replies, correct addressee, relevance.                         |
| Optional contribution   | A concrete addition or fitting reaction to the current conversation; interest alone is not sufficient.         | Unnecessary comments, repetition, interruption, useful contributions. |
| Due commitment          | A reminder or other previously established promise is still relevant and has not been cancelled or superseded. | Fulfilment, lateness, duplicate delivery, stale reminders.            |
| Future material sharing | An actual video or eligible meme, relevant here and suitable now; this capability is not enabled yet.          | Useful shares, interruptions, repeated items, unsupported claims.     |

Optional contributions and new topics compete for the same conversational
attention. They must not become separate allowances that increase total chatter.
A timer is a chance to reconsider an action, not an obligation to speak or to
schedule another timer. Distinguish fulfilling a request from autonomous activity;
silence after a message is not reliable negative feedback.

The current group prompt prohibits new topics. Each batch of incoming messages
can wake the planner, and reminders create internal notice lines that also wake
it. There is no separate idle-topic scheduler. Removing the prompt prohibition
alone therefore does not implement autonomous idle activity.

First compare a small prompt change against the existing policy in replay. It
should require a fitting, specific contribution for optional speech, retain the
new-topic prohibition, and remove encouragement to fill a knowledge gap with an
unnecessary comment or question. A short empathetic response or fitting joke can
still be useful; factual novelty is not the only reason friends speak. If that
is insufficient, test explicit information about recent autonomous contributions.
Do not assume a fixed cooldown, random sleep, or extra per-turn judge call is
necessary before measuring the failure.

Future sharing needs its own experiment after the delivery tools exist. Distinguish
a public shareable item from a private conversation screenshot; availability in
another chat is not sufficient to permit forwarding it. Deduplicate and bound
shares, do not chase a response, and do not chain timers when nobody answers.

## Continuity and evidence

The persona and the account's operational identity must agree: she is the chat
bot replying through this account, even when her persona describes a human
character. Both planning and writing need that identity alongside the configured
name and current display name. Resolve “bot” or “AI” from context; it can refer
to her, another service, or a general technology. A display name containing
“bot” does not establish its owner's identity.

Keep who is being discussed separate from who is being addressed. Friends can
discuss her without inviting a reply. A complaint about her not responding must
not become an unrelated request for technical help. Later clarification can
correct earlier planner interpretations. Generic bot references should not be
added to the fast-call aliases. The synthetic `tests/replay/bot-reference.jsonl`
cases cover these distinctions; review reply meaning separately from speaking
decisions. Silence alone cannot demonstrate correct reference resolution.

Natural explanations of subjective state, such as having missed a remark, are
allowed; they do not each require telemetry as proof. The target is consistency
with known actions and the surrounding conversation. Make received messages,
decisions to wait or stay quiet, send results, and pending commitments available
for self-inspection when useful. Unknown machine state does not establish a
contradiction, and receiving a message does not prove that she understood its
intent. State observations should support ordinary conversation rather than
turn replies into diagnostic logs.

`inspect_self` is a read-only, zero-argument query bound to the current chat and
limited to once per turn. It reports a timestamped snapshot of the current
transport, recent received and own-message records, queued messages, pending
reminder count and next due time, and a bounded set of retained action receipts.
Only requested snapshots reach the writer. The query is not a monitor that wakes
her up, and it does not add permission to speak. Message timestamps are not
process-receipt timestamps; the current queue excludes messages already taken
into the active turn. Missing records, database errors and restored analysis
without a tool receipt remain unknown. This initial query has neither a complete
connection history nor independent evidence of QQ login or recipient read state.

An adapter connection, an account reported online, a send acknowledgement, and a
recipient reading a message are distinct observations. OneBot connection state
alone cannot explain an earlier delay. Both NapCat and SnowLuma expose current
status, but neither substitutes for lilia's own action history. In the inspected
[SnowLuma status implementation](https://github.com/SnowLuma/SnowLuma/blob/3bd74acb60e45fed7fa0451be11c54905dee0670/packages/onebot/src/actions/info.ts),
`good` includes bridge health; the inspected
[NapCat status implementation](https://github.com/NapNeko/NapCatQQ/blob/3420f0b76d7dc0ac92cde1663f21ea27f61e13bb/packages/napcat-onebot/action/system/GetStatus.ts)
uses a constant `good`. This difference is useful for diagnostics, but does not
by itself justify changing adapters. Media, history, reconnect and send-result
behaviour need deployment-specific compatibility tests before a migration.

Keep the following meanings distinct, even when their initial representation is
small:

- Persona settings describe the character, rather than events that happened.
- A sourced statement proves what somebody said. A bot's self-statement is not
  independent evidence that an external experience occurred.
- A successful tool result supports a bounded claim about an action or material
  accessed. Reading a summary is not watching an entire video.
- A commitment has a due time and lifecycle: pending, fulfilled, cancelled, or
  superseded. Existing reminders already provide part of this machinery.

A preference or opinion may change. Tests must distinguish an acknowledged
change or correction from accidental contradiction. Semantic similarity is
useful for duplicate retrieval, but is not itself a contradiction detector.
Preserve source, subject, time, and scope when applying corrections; a change
about one person must not overwrite another person's statement.

Private facts may be read only in their originating private chat. Exact
deduplication and approximate replacement must respect that boundary too:
different private chats, and private versus public facts, must not suppress or
delete one another. Public group facts continue to share the existing public
scope. Apply the same read rule to the bot's self-facts before selecting recent
or retrieved notes.

## Evaluation

Use three complementary evaluations:

1. Decision probes: addressed replies, group questions, two-person exchanges,
   closing reactions, optional contributions, and reminder notices. Score the
   decision separately from the wording. A lower overall reply rate alone can
   hide missed replies.
2. Paired, blinded continuations: judge relevance, naturalness, useful content,
   and unsupported details. Replacing a human's earlier lines with bot lines is
   a local continuation test; it does not establish this bot's identity or
   consistency across sessions.
3. Continuous scenarios retaining the bot's identity: facts and corrections,
   preferences, self-claims, commitments, context trimming, and restart. Include
   both cases where silence is appropriate and cases where a response is owed.

Structural assertions cover source IDs, subjects, scope, timestamps, state
transitions, and actual tool receipts. Naturalness, irony, relevance, and general
free-text contradictions require semantic review. Do not turn a permissible
optional contribution into a mandatory-silence assertion.

Split private examples by time. For a cutoff, freeze the corresponding learning
state as well as the visible transcript: facts, summaries, expressions, jargon,
sticker state, and fitted addressee priors can all carry later information.
The current `--habits` import has no historical cutoff. A historical evaluation
using a present-day learning database must disclose this limitation.

Keep source snapshots immutable and run each variant on an isolated working
copy. Continuous and restart tests need legitimate state changes in that copy;
requiring all state differences to be empty would invalidate the test itself.
Raw private samples and traces remain in the deployment's private evaluation
area. Reports use scenario IDs and aggregate metrics. Synthetic public fixtures
must not imply that their invented source IDs refer to real logs.

## Planner and writer experiment

Keep the existing `model.planner_writes` comparison as an explicit experimental
axis. Both modes can use the same base model; the difference is the pipeline.
Direct planning-and-writing also changes expression selection and available
context, so a result cannot be attributed to model quality alone.

Compare current versus candidate speaking policy within each pipeline on the
same scenarios and initial state. Report optional-comment errors, addressed
misses, content preference, continuity, and latency separately. Include the
union of reply and silence decisions; evaluating only cases where both variants
speak hides the policy difference. Keep seeds, configuration, prompt versions,
and model identities in a run manifest. Existing short continuation rankings
remain useful evidence, but do not replace the continuous tests above.

### Running the speaking-policy pilot

`scripts/eval_speaking_policy.py` runs these four combinations against
`tests/replay/speaking-policy.jsonl`. The fixture currently contains four
addressed-response cases, six clear silence cases, and nine optional-response
cases. The candidate stays in
`tests/replay/prompts/planner-group-selective.md`; the built-in policy is unchanged.

Pass `--binary`, `--config`, `--cases`, `--candidate-group-prompt`, and a new
`--out` directory. `--dry-run` validates the inputs without making model calls.
`--repeat`, `--jobs`, and `--timeout` control repeated runs, concurrency, and each
process's deadline. Run API-backed evaluations where the credentials already
live; the script receives the environment rather than loading a secrets file.

Each process gets one scenario, a fresh replay store, and an explicit full
planner template with either group policy inserted. Model identities and
endpoints stay as configured; fallbacks and cache keepalive are disabled. No
live habits or sticker database is imported. This isolates a single decision,
not learned-memory behaviour, timers, or a continuous conversation.

The output directory contains input hashes and execution order in a manifest,
structured results, aggregate denominators, and raw logs for review. Model-call
failures, missing output, and timeouts are invalid runs, never successful silence.
Any invalid run makes the command fail after saving its report. Compare four-way
complete results, or explicitly match the common valid scenarios before drawing
conclusions. Optional reply counts remain descriptive until their content is
reviewed.

## Learning mechanisms to borrow

The inspected upstream mechanisms update external state or prompts, not model
weights. Their implementation is evidence of a mechanism, not of improved
conversation quality:

- MaiBot's [expression learner](https://github.com/Mai-with-u/MaiBot/blob/062d45cf8bd4272ac57d7ec03fcf405e5a458211/src/learners/expression_learner.py)
  validates sources before storing expressions. Its [memory feedback service](https://github.com/Mai-with-u/MaiBot/blob/062d45cf8bd4272ac57d7ec03fcf405e5a458211/src/A_memorix/core/runtime/services/feedback_correction_service.py)
  associates corrections with original retrieval hits and supports rollback.
- AstrBot provides [knowledge retrieval](https://github.com/AstrBotDevs/AstrBot/blob/95add804c46d28ef91f80a05b975f50a127fead4/astrbot/core/knowledge_base/retrieval/manager.py)
  and persona infrastructure. Its independently maintained [self-learning plugin](https://github.com/NickCharlie/astrbot_plugin_self_learning/blob/9cbe0941da501779932e726f35bb8c17be9de6c7/services/learning/persona_learning.py)
  includes a path that applies a persona update before creating its review
  record. A review record alone is not an approval barrier.
- dsh-bili-whale combines a [scheduled persistent session](https://github.com/Alterssss/dsh-bili-whale/blob/3e11454a5961300aa7094df0f08e630bd39999dd/lib/scheduler.js)
  with [feed selection informed by diary and feedback state](https://github.com/Alterssss/dsh-bili-whale/blob/3e11454a5961300aa7094df0f08e630bd39999dd/tools/commands/feed.mjs).
  The useful experiment here is an actual external action followed by a bounded
  memory and relevant sharing opportunity. Agent-written diary prose alone
  does not establish the truth of an experience.

Proceed from a speaking-policy baseline and scoped memory correctness to
targeted expression or correction experiments. Add bounded external experiences
only with an explicit question about their conversational value. Automatic
persona rewriting and an autonomous timer loop are not prerequisites. Keep each
experiment reversible and retain the baseline when the evidence is inconclusive.
