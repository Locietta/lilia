# lilia design

Conversation-quality requirements, evaluation boundaries, and the next learning
experiments are in [conversation-quality.md](conversation-quality.md).

## Shape (milestone 1)

```text
SnowLuma (Podman, OneBot 11 ws server on 127.0.0.1:3001)
   │  forward websocket, Authorization: Bearer
   ▼
net::WebSocket ── onebot::Session ── chat::Responder ── google::Client / anthropic::Client (or opencode::) ── model API
                                          │          └─ google_decision::Client (or opencode SystemOne) ── decisions API
                                     store::Store (SQLite: messages, llm_calls)
```

- **`net/`**: RFC 6455 client over `lighter::Tcp`. Plain `ws://` only, with a
  numeric host. The handshake verifies `Sec-WebSocket-Accept`. Writes are
  serialized; pings are answered inside `receive()`.
- **`onebot/`**: one `Session` per connection.
  - Actions are JSON requests tagged with an `echo`; responses complete the
    matching pending call.
  - `run()` reads frames until the connection dies (or no frame arrives for
    95 s, since SnowLuma sends a heartbeat every 30 s), then fails every pending
    call with `DISCONNECTED`.
  - Segments keep their data as `glz::generic_i64`, so ids stay exact and
    unknown segment types survive.
  - `onebot/catalog.*` (2026-10-26) keeps a curated allow-list of 20 read-only
    OneBot 11 actions and server extensions (message, forward, history and essence queries,
    group/member/honor/notice/file info, stranger/friend/group lists, connection
    status), resolves unicode emoji or QQ face names to `emoji_id` for
    `set_msg_emoji_like`, and summarises raw action payloads into bounded text
    for the model.
- **`chat/`**: one model loop per turn.
  - Every batch of new messages gets a turn; whether she speaks is the
    model's call, and how often she chimes in is a matter for its prompt.
    An @, a reply to her, a private message or her name (ASCII aliases as
    whole words, never inside a link) selects the shorter called batching timings. Until
    2026-10-23 a gate stood in front, after MaiBot's: a `talk_value`
    threshold of messages with silence as credit, and a backoff after two
    silent turns (15 s doubling to 5 min). The threshold was 1 live, so it
    did nothing; the backoff held her back where she might have chimed in,
    by a rule the model could not see, and the calls it saved are cheap.
    So did her day: asleep 01:30–07:00 and two busy stretches drawn at
    random, answering calls 1–5 minutes late. Her character is the persona
    and the prompts, not a timetable; people are up at night too, and a
    random delay looks like lag.
  - On every connection she reads each allowed group's newest 100 messages
    and stores what she missed (not for a chat she has never seen). Whoever
    called her in the last half hour is answered late; the next turn is told
    she just came back online.
  - The worker batches unseen arrivals with cadence-aware pacing targeting a
    decision or reply within ~15 s: by default, 6 s of quiet, 8 messages from
    others, or 15 s since the oldest unseen arrival. An @, quote of her, her
    name or a private message uses 3 s quiet and a 10 s age cap (adaptive
    shortening: fired reminders skip debounce, and substantive/punctuated
    directly addressed human messages shorten quiet to 1 s while bare pings,
    fragments, URLs, media placeholders and pokes keep 3 s); an active
    conversation window (`chat.active_window_seconds`, default 300 s after her
    last reply or sticker) uses 4 s quiet and a 12 s cap. When 3 or more
    unseen messages from others arrive within 12 s (a burst), quiet and age
    are capped at 4 s and 12 s so she wakes promptly to reply or `wait` as
    the topic unfolds. `chat.debounce_quiet_seconds`,
    `debounce_max_messages`, `debounce_max_seconds`, `called_quiet_seconds`,
    `called_max_seconds`, `active_window_seconds`, `active_quiet_seconds` and
    `active_max_seconds` configure these limits. Consuming the queue resets
    its first-arrival time. The arrival event interrupts the timed wait to
    recompute limits; replay skips batching (`realtime = false`).
  - In a group turn where nobody @ed, quoted or named her, a reply the
    model itself marks `to_her` "no" (or "unsure" outside an active
    conversation window unless approved by the speaking gate) is held back
    with probability `chat.unaddressed_drop_probability` (default 0.9;
    2026-11-07, when she was sending as many lines as the rest of a
    four-person group).
    The model reads a receipt saying she kept out of it, and the turn ends,
    so it cannot try again under another label. Replay's `must_speak`
    turns are exempt. The group prompt separates addressed/continuing replies,
    fitting short reactions/stickers/contributions, and quiet observation.
  - Immediately before a reply's first bubble, even after typing, new unseen
    rows beyond the model's rendered-log row watermark cause a refusal if
    the target's sender wrote again or somebody called her. This happens at
    most once per turn. The Chinese tool receipt ends the round's remaining
    calls, then the log refreshes before the next model request. Between
    bubbles, another line from the target's sender stops the remainder;
    only successfully sent bubbles enter the receipt and stored log.
  - The model (`prompts/chat.md`, `model.model`, `chat_reasoning_effort` or
    thinking off) keeps one history per chat, as MaiBot's does
    (`chat/session.*`, 2026-10-11).
    - It is rendered each round from the stored lines after the window's
      anchor (`#<row id> [HH:MM] name(qq)→addressee: text`) with the model's
      own rounds among them: its analysis, its tool calls and their results.
      Between window trims, turns stay strictly append-only (with per-row
      rendered text and image snapshots frozen in `ChatState` on first main-model
      render, `window_earlier` snapshotted per anchor, and `context_images`
      using `2×`-then-`1×` hysteresis synchronized with `log_anchor` trims past
      1.3× window size) so consecutive turns share an immutable cached prefix
      (required for Gemini implicit caching, which misses completely when
      `contents[0]` changes). When the window anchor advances (triggered by
      message counts/bytes, accumulated `state.records` + `record.extra`
      image weight, or synchronized image overflow) or on restart, older turns
      are pruned down to `k_kept_turns = 1` completed turn with its matching
      tool results. On `ErrorCode::CONTEXT_EXHAUSTED` (including Anthropic
      `StopKind::CONTEXT_EXHAUSTED`), the turn force-trims the window and
      bounded current-cycle records and retries once. The newest window
      summaries (below) lead it.
    - Its rules depend on the chat (2026-10-12): `chat_group.md` (whom a
      line is said to, when to chip in) or `chat_private.md` (MaiBot's
      private prompt: everything is said to her; mind the other's pace).
    - Who a line is said to (`chat/addressee`, 2026-10-12): `→你` / `→小明` /
      `→全体` from its @s and quotes, quotes as `[回复 #row 小明: …]` (hers
      restored from her stored segments), computed once per row. An @ without a
      name is named when stored. Chat rendering, prompts and tool receipts use
      consistent second-person phrasing (`(你自己)`, `→你`, `你回复了 #n`). LLMs
      find the addressee of a group-chat line far better with this structure
      than from text (Tan et al. 2023; Penzo et al. 2024): in a four-person
      group, friends say 你 to each other.
    - Each round it calls tools directly without redundant pre-tool prose
      (`chat/tools/registry.*`, extracted 2026-10-26). A stable, 100%-static
      across-turns core (prefix-cache safe) contains `reply`, `stay_silent`,
      `wait`, `react`, sticker search and sending (`find_sticker`,
      `send_sticker`), and `search_web` when available, plus `call_tool` and
      `find_tools`. `call_tool(name, arguments)` reaches the less common tools;
      its compact catalog lists the tools available here (preserving compact
      guardrails such as `repeat`'s no-commitment warning). `find_tools(query)`
      returns their complete schemas and the read-only OneBot action catalog
      (2026-10-31). The list stays fixed throughout a turn. Deferred tools
      include `run_script`, expression search (`find_expressions`, up to 8
      MMR-ranked learned expressions), `poke`, `recall_own_message`,
      `query_onebot_action`, `repeat`, `search_history`, `look_up_person`,
      `look_up_term`, `remember`, fact updates and deletions (`update_fact`,
      `forget_fact`), `inspect_self`, reminders (`set_reminder`,
      `cancel_reminder`), and `view_image`. Sticker library maintenance
      (`update_sticker`, `merge_stickers`) is kept off the chat model; the chat
      model acts strictly as a sticker consumer. The OneBot gateway confines
      group and message queries to the current chat, translating `#<row_id>` to
      message or forward IDs. Dispatcher calls use the inner tool's
      availability, limits and receipts, and log the inner name and arguments.
      Tools declare a `ToolEffect` (`ACTION`, `QUERY`, `HOUSEKEEPING`,
      `CONTROL`): when a round executes one or more successful `ACTION` calls
      with no `QUERY`, `wait`, or failure, the turn auto-ends without wasting
      an extra `stay_silent` round. No call means silence. An anti-loop guard
      stops stalled turns if the exact same non-progress call set repeats
      across consecutive rounds or three consecutive rounds fail without
      progress.
    - Reminders (2026-10-24) are her own timer, for what she said she would
      come back to ("十分钟后喊大家"). They are stored (`reminders`), so a
      restart keeps them; the pending ones are listed in the tail. Every 15 s
      a watcher fires the due ones: each becomes a notice line
      "（提醒）你 21:30 定的提醒到了：…" (sender `提醒`) that calls her like an
      @, and the model decides what to do; one fired while she was offline
      says how late it is. At most 5 pending per chat, 1 minute to a day
      ahead, 2 set per turn. Replay fires them on its own clock, before the
      next line.
      The calls of a round run in order, as MaiBot runs them (2026-10-12): a
      reply and a sticker, or a look-up and a reply, take one round; `wait`
      and `stay_silent` end the round, and the calls after them are answered
      as not run. In a private chat a new message ends a wait (MaiBot's); in
      group chats a wait wakes early when someone @s or replies to her
      (`state.flow.addressed`).
      Results are short ("你回复了 #n", "等了 N 秒", what a search found);
      her bubbles show up as her own lines. The chat tool step can carry extra
      parts after the tool result (`record.extra`, following outcomes in the
      same user turn): `search_history` loads the hit's message rows, runs
      `chat::pictures_of`, and appends every archived image with short labels
      (`结果 N 的图片：`, `#row 的图片：`) plus a closing note
      (`（以上是搜索结果里的历史图片，结合上面的文字看。）`), making historical
      `[图片]` visible to the model. This only covers allowed chats whose media
      was archived. Side actions are its calls too: it is told that people are
      repeating a line or that someone poked her, and decides whether to join or
      poke back.
    - Per round only a tail changes: the first new line, facts about the new
      lines (a poke, her name in a line that does not @ or quote her, 复读),
      presence, an objective rhythm and recent-participation summary
      (`rhythm_summary`), pending reminders, compact visible facts for recent
      active speakers (`Memory::active_speaker_briefs`, DB-only without
      embeddings), counts of visible facts about the caller and herself,
      matched slang terms (without meanings), a short recall cue, bounded style
      references, and the time. Expression lookup and memory recall run
      concurrently before round 0 (`lighter::when_all`). Whom a line @s or
      quotes is on the line itself and is not repeated. `look_up_person` reads
      the facts on request, including her own with target `self`;
      `look_up_term` explains slang terms on demand (limit 3 per turn);
      `search_history` can follow a recall cue (2026-10-31).
      Each rendered request logs the tail's byte counts by section and in total,
      without logging its contents (2026-10-31).
    - `inspect_self` reads a timestamped snapshot of this chat's recent
      message records, retained action receipts, pending queue and reminders,
      plus the current OneBot connection. It runs at most once per turn and
      returns the snapshot as a tool receipt. Missing records stay
      unknown; it neither wakes her nor creates a background monitor. See
      [conversation-quality.md](conversation-quality.md) for the identity,
      state and evaluation boundaries.
    - `to_her` is the model's reading of the reply's target (called,
      likely, group, unsure, no); for `no` she is
      chipping in, for `group` (said to everyone, 2026-10-13) that it
      answers as one of them and was not asked itself. Hand labels showed
      lines to everyone read as `likely` without it.
      Every call is logged in `planner_turns` (tool, argument, target,
      to_her, her messages, the round's analysis), kept 180 days.
    - Hindsight feedback (2026-10-12 to 2026-10-31, after MaiBot's
      reply_effect): the helper model judged, after the fact, whom each line
      was said to and how her messages went down; a logistic prior fitted
      on those labels was shown to the model for lines that name no one
      (「像是在对她说」的可能：#n 低/中/高). Removed on 2026-10-31 with its
      tables, `lilia feedback` and the `feedback` config section: on 100
      hand-labelled lines of the friend group, 3 runs each, the hint made no
      measurable difference (to_her agreement 29/48 with it, 34/48 without;
      per-line sign test p=0.74). The judge agreed with the hand labels on
      her-or-not for 80 of 86 lines, on whom for 51.
      `scripts/addressee_label_page.py` makes the hand labels.
    - `lilia replay <probes.jsonl> --probe` runs one turn per expected line
      of a synthetic set (`tests/replay/addressee.jsonl`: quotes, @s, her
      earlier lines) and counts intrusions, misses and to_her agreement.
      `lilia replay --probe-db <copy.db> --labels <labels.json>` does the
      same for hand-labelled lines of a copy of lilia.db: each gets its
      stored context, the last three of others' lines new, and one turn; it
      prints row ids and decisions only, never what anyone said (2026-10-13;
      labels from a file since 2026-10-31).
    - Past twice `context_messages` / `context_bytes` the anchor moves to
      keep 1×. Message counts include only other speakers; her intervening
      bubbles remain and still count toward the byte limit. Consecutive own
      bubbles share one rendered line, preserving each row id and its
      quote/addressee metadata. Record and picture boundaries start a new line.
      Older own text stays intact for conversational continuity and stable
      caching; no moving last-two-replies elision rewrites the log.
      Rounds about lines no longer shown go. The lines it will drop are summarised
      first (2026-10-19): the window keeps growing, still one cached prefix,
      until their window summary is stored, and only then moves, to the row
      the summary ends at (at 2.5× it moves anyway). Before, the summary was
      written after the move, so for a turn or two the dropped lines were
      neither shown nor summarised. After a restart the history is the
      stored lines again, with her rounds about them restored from
      `planner_turns` (2026-10-19): each its analysis and a note of what it
      did ("重启前的记录。当时：reply #812"), not the calls themselves.
      Before, a deploy wiped why she had said what she said.
    - Window summaries (2026-10-12, after MaiBot's mid-term memory): whenever
      the anchor is set, the lines up to it that no window summary covers (at
      most twice `context_messages` from others, plus her intervening bubbles)
      are summarised whole
      (`prompts/window_summary.md`: threads, who thinks what, what was
      settled, with recall cues). Since 2026-10-19 the summariser also gets
      her own rounds about those lines (`render_rounds`: analysis and
      results), which only she knows, and keeps her stances and promises as
      hers, so she can still stand by what she said once it scrolls out. The newest 3 lead the model's log, in
      the cached part (10 until 2026-10-31); recall can point to an older one,
      and `search_history` can read it. MaiBot shows
      none of them, only the one recalled (a cue above 0.8 against the last
      12 lines); showing the newest is lilia's choice.
    - Limits: 16 rounds per turn, 3 waits in a row (MaiBot's), 3 replies per
      turn (lilia's), waits of 1–60 s. Per turn, 2 web searches, 3 person look-ups,
      3 slang term look-ups, 3 expression searches, 3 sticker searches,
      3 reactions, 2 self-recalls, 3 OneBot read-only queries and `memory.max_searches` history searches.
      Replay passes waits in simulated time.
    - Each tool is one entry of a table in `chat/tools/registry.*` (2026-10-13;
      extracted from `turn.cpp` and `session.cpp` on 2026-10-26): whether
      the chat offers it this turn, its calls per turn, what a call does.
      A mistake gets a receipt and the round goes on, so the model sees it:
      a tool that is off here ("现在用不了 X。") or does not exist, a limit
      reached ("这次已经用过 N 次 X 了"), her own line as a reply target, a
      wait without seconds, a target not shown. Nothing is silently repaired.
      Replay's `must_speak` is one guard on the tools that stop a turn plus
      the end of the turn.
  - One chat model runs the agent loop and writes `reply.messages` itself.
    Its prompt includes `persona.md`, `voice.md` and `reply_text.md`.
    Dialogue examples come from `voice_examples.md` in the data directory,
    beside the persona, appended to `voice.md` and reloaded with it: they are
    real excerpts of the chats, which are private, so the tree carries none.
    The tail carries matched slang terms, hints to memory, and up to four
    bounded round-0 style/behaviour references (shared with recall's embedding
    in `"none"` mode; not re-fetched on mid-turn `refresh()`). `find_expressions`
    retrieves up to eight on demand and `look_up_term` explains slang terms on
    demand. Delivery cleanup and limits apply to tool text; an empty result
    gets a receipt asking her to write again. Replay's forced reply uses the
    same model.
    The two-stage writer and expression selector were removed on 2026-10-30.
    `model.model` names the chat model, `chat_*` optionally overrides its endpoint,
    `fallbacks` supplies backups, and `max_tokens` defaults to 4096.
    Helper settings remain separate. Old planner/writer config keys are rejected.
    Database tables retain their historical names. Schema 21 records each call
    in `llm_calls.purpose`; old rows keep an empty value. `planner` means a
    chat turn, retained for continuity. Other purposes are `search`,
    `window_summary`, `learning`, `review`, `jargon`,
    `jargon_inference`, `jargon_word_inference`, `jargon_compare`,
    `sticker_tagging`, `sticker_usage`, `decision:gate`, `decision:review`,
    `decision:jargon_compare` and `decision:jargon_scope`. Legacy calls may
    have purpose `digest`, `rolling_summary` or `hindsight`.
  - `delivery` preserves the model's bubble boundaries in `reply.messages`.
    - Each of the first three entries is one QQ bubble; blank entries and bubbles
      emptied by repair are dropped. Legacy `text` is accepted as one bubble.
      Short is one casual bubble (`short_reply_chars = 40`), normal up to three
      (`normal_reply_chars = 100`), long one deliberate long message
      (`long_reply_chars = 300`). In groups, `to_her` `"no"` (or `"unsure"`
      outside an active conversation window) clamps to `short`; `"group"` and
      active-window `"unsure"` clamp to `normal`.
    - Repair applies to each bubble. Casual character and byte budgets apply
      across the bubbles; an oversized casual bubble ends at the last comma,
      space or sentence end within budget, falling back to a UTF-8 boundary.
      All-empty repairs return the retry receipt.
    - `typos` may swap in a homophone and send a correction quoting it.
      Sent originals are archived with clean pre-typo text and segments, and
      delivery receipts and own facts use that clean text. Corrections are
      wire-only, with no extra database row; the original is already correct
      in history. Corrections may add a bubble beyond the model's three.
    - The first message counts typing from the round's model call; later
      messages keep their own typing time. Each wait is capped at six seconds.
    - A deliberate long reply (`ReplyStyle::LONG`) goes out whole and
      untouched: it relaxes casual prose and punctuation rules, allows
      concrete facts/dates from `search_web`, preserves CJK parenthetical
      explanations (`keep_asides`), and keeps parenthetical explanations.
    - The first message quotes or @-mentions its target only when the model
      asks (`quote`, `at`).
  - What the models see (2026-10-11). A quote is stored as part of the text
    ("[回复 小明: 前二十字…] 内容"). QQ faces render by name, cards by their
    prompt and title, forwards as a preview of their first nodes (inline, or
    fetched with `get_forward_msg` like an image description). Notices of
    non-ignored groups become lines from "群通知" (sender 0, negative ids) that
    never start a turn: pokes, reactions, essence, joins and leaves, mutes. A
    recalled message is stored as "[已撤回]" (its segments stay) and is never
    answered. Muted, she stores messages but makes no model calls. Her group
    card, from `get_group_member_info` on connect, is her name in each group.
  - Prompts are laid out for prompt caching (2026-10-11). The log window is
    anchored and only grows between trims (MaiBot's 2× then 1×), so a turn's
    log is a prefix of the next one's. The model gets the place and
    the numbered log as one cached part, then a tail with what changes per
    turn, the time last. Tools never change between rounds; a tool she cannot use right now answers
    with a receipt instead.
  - `lilia replay <chat.jsonl>` runs the same ingest and turn code on a
    recorded or synthetic log without a OneBot server and prints every decision;
    `scripts/replay-remote.sh` runs it on cachy with the live keys. A
    recorded line carries the message as QQ sent it, anonymised (2026-10-19:
    before, an export script rendered it to text and lost quotes, @s and
    more), so lilia renders it as live: quotes and @s point at the replay's
    ids, pictures go through the archiver from files beside the log. A line's
    `time` (when it was said) has the chat play out today at that time of day,
    as every line shows its time; without it the log starts at 20:00. With
    `--continue-at <n>` she gets one turn right before line n, after its
    pictures are archived and, with memory, the chat indexed and what lies
    above her window summarised; she must reply, or with `--free` may stay
    silent. `--habits <db>` brings what she learned live (expressions, the
    slang she knows), and the replay chat joins
    every sharing group so it reaches her as in the real groups. Synthetic
    logs stay text (`tests/replay/*.jsonl`).
- **`archive/`**: copies the media of allowed chats (pictures, stickers,
  voice, video, files) into `<data_dir>/media/<sha1[:2]>/<sha1><ext>`.
  - **Why:** the QQ client cache on the host is pruned after a few days, and
    Tencent's download links expire.
  - **Sources, in order:** the segment's `url`; a container `path` mapped
    through the protocol container's bind mount; `get_group_file_url`; `get_file`.
  - **Bookkeeping:** content addressing deduplicates files. The extension
    comes from magic bytes, and each segment gets a row in the `media` table,
    including failures and `too_large` (default cap 50 MB).
  - **Concurrency:** dual-lane slots per media segment — up to 4 concurrent
    fast-lane downloads (`image`, `sticker`, scheduled ahead of bulk segments
    within mixed-media messages) and 2 concurrent bulk-lane downloads (`voice`,
    `video`, `file`), with `get_forward_msg` outside both lanes so large files
    never stall a fresh photo waiting on `image_wait_seconds`. Media from other
    chats is never fetched.
  - **Pictures (2026-10-19):** the models see them themselves. A stored photo
    is not described in advance: one sentence about a picture seen once says
    little and cost a model call before every turn. Its line reads `[图片]`
    and the model gets the picture as an image right before the line
    (`chat/pictures`, sized by `image/preview` to fit 1024 px), in the cached
    part of its log for as long as the line is shown. A sticker the
    collection has learned reads as its learned description (`[表情: …]`);
    one it has not learned yet goes as a picture too. Animated GIFs
    (`image::for_model`) become one JPEG contact sheet of up to 6 evenly
    sampled frames (2 frames 2×1, 3–4 2×2, 5–6 3×2; white background, thin gray
    border; max side 1024). `Picture` records `animated` and `frame_count`;
    chat rendering puts a short note before the contact sheet
    (`（这是动图，共 N 帧，已取帧拼成一张图，按从左到右、从上到下排列）`).
    Sticker tagging also sends the contact sheet instead of the raw GIF, with a
    prompt note that frames are ordered left-to-right/top-to-bottom. One-frame
    GIFs keep the old behavior (kept as-is when small, or decoded/scaled to
    JPEG). The contact sheet composites frames on the logical screen background:
    disposal 2 clears the disposed frame's rectangle to transparency when that
    frame has transparency, or restores the background colour otherwise. The
    canvas starts transparent whenever the first frame has transparency,
    regardless of its transparent index or the background index.
    When there is no global palette or the background index is outside it,
    the background remains transparent, including for opaque frames' disposal 2.
    Total decoded pixels across all frames are capped at
    `40 << 20` (about 42 M); an animated GIF's raw bytes are no longer handed to
    the model.
    A turn waits up to `image_wait_seconds` for the pictures of its new messages
    to be fetched. Chat windows cap inline images at `chat.context_images`
    (default 4, with `2×`-then-`1×` monotonic hysteresis synchronized with
    `log_anchor` trims past 1.3× window size) and read media in chunks via
    `Store::messages_media`. Historical `[图片]` also become visible when
    `search_history` returns hits from allowed chats: the tool step appends up
    to 4 archived pictures in hit-relevance order with short labels
    (`结果 N 的图片：`, `#row 的图片：`) and a closing note
    (`（以上是搜索结果里的历史图片，结合上面的文字看。）`).
    Window summaries receive the same per-image animation notes, so their
    contact sheets keep the frame ordering. Before, a `vision_model` call
    described every picture and sticker in a sentence and the models only ever
    saw that.
- **`store/`**: SQLite in WAL mode, split by domain (2026-10-26:
  `store/types.h`, `message_store.*`, `memory_store.*`, `learn_store.*`,
  `sticker_store.*`, `telemetry_store.*`, with schema creation and migrations in
  `store.cpp`). All non-ignored chats (`chat_stored`, i.e. every chat not in
  `chat.ignore_groups`) are stored in `messages` (`#<row_id>` timeline source of
  truth) and feed `learn/` and `sticker/`. Media archiving (`archive/`), vector
  indexing (`memory_chunks`), reconnect history backfill (`catch_up`) and turn
  waking remain restricted to allow-listed chats (`chat_allowed`: in
  `chat.groups` or `chat.private_users` and not in `chat.ignore_groups`).
- **`main`**:
  - A `TaskGroup` owns the supervisor and every reply worker, so SIGTERM
    cancels everything structurally.
  - The supervisor reconnects with capped exponential backoff (1 s to 60 s).
  - Message events are ignored until `get_login_info` has identified the bot.

Everything runs on one libuv loop thread. SQLite calls are synchronous; their
latency is negligible at this scale. Large media is read, hashed and written a
megabyte at a time with the loop free in between, and every model call has a
deadline (2026-10-11).

Model calls (2026-10-11):

- Per-link `provider::FallbackBreaker` (`provider/cooldown.*`, shared across
  `call_chat`, `provider::Chain` and `provider::DecisionChain`, including
  single-link decision chains) puts failing endpoints into tiered cooldowns
  (hard/quota/auth 30–60 min, 429 1–10 min, soft after two consecutive failures
  2–10 min) with send-time re-check, single-flight probe exclusivity, monotonic
  link epochs (so stale late responses cannot clear newer failures), and
  concurrent failure deduplication; `ErrorCode::QUOTA_EXHAUSTED` (even on HTTP
  400 billing/quota responses) fails over immediately without retrying, while
  request-intrinsic errors (`400`/`422`/`CONTEXT_EXHAUSTED`/`INVALID_REQUEST`/
  `CONTENT_BLOCKED`) never cool down a healthy link. Homogeneous
  `DecisionChain` short-circuits request-intrinsic failures instead of cascading
  across fallbacks, budgets per-link timeouts within `DecisionRequest::total_budget`
  without letting budget-truncated timeouts trip the shared breaker, records
  per-link failure telemetry in `llm_calls`, and propagates outer coroutine
  cancellation cleanly out of `with_timeout(settle(...))`. Heterogeneous
  `Chain` only short-circuits local `ErrorCode::INVALID_REQUEST`. Single-image
  `CONTENT_BLOCKED` failures are negative-cached in `PictureCache`
  (`decision_blocked_by_sha1`) while ambient-image skip results are scoped per
  chat/row (`ChatState::ambient_by_row`).
- The summary recall runs before the model loop (in parallel with round-0
  expression retrieval).
- `provider::Usage::input_tokens` and `llm_calls.input_tokens` universally store
  **uncached** input tokens across all providers (Google subtracts
  `cachedContentTokenCount` from `promptTokenCount`). `Store::tokens_since`
  counts billable-equivalent tokens (`input + output + cache_write + cache_read / 10`).
  `chat.daily_token_budget` counts only calls made for chats.
  `learning.daily_token_budget` (rolling 24 h) holds back learning batches;
  learning from busy groups can no longer silence her.
- Each endpoint (`base_url`, the chat model's, each fallback's)
  names its `provider` (2026-10-22): `anthropic` (any Anthropic-compatible
  Messages API), `opencode` (OpenCode Go, `provider/opencode.*`), `google`
  (AI Studio), or `google-vertex` (Vertex AI). Each endpoint also accepts
  `vision` (default `true`; `chat_vision` overrides the chat primary): when
  `false`, inline `ImagePart`s are replaced by a short text placeholder
  (`"[图片：当前模型不支持看图]"`) so text-only fallbacks never 400 on chat or
  summary images, while `make_vision` skips non-vision helper fallbacks so
  sticker tagging never strips the sticker image. OpenCode
  speaks the same Messages API on its `/anthropic` route, DeepSeek included,
  but refuses a call without `x-opencode-session`. Every call carries its
  conversation (`provider::CallContext`): a hash of the chat key
  (`session_id()` in `calls.h`), stable across restarts and without the QQ
  number. Its hosted `web_search` does nothing (see web search below).
  Model names pass through unchanged, including `gemini-4-argon`; no
  model-specific allow-list or tool-call branch is needed. To switch only chat
  while retaining the helper endpoint, set these fields in `model`:

  ```json
  {
    "model": "gemini-4-argon",
    "helper_model": "<existing helper model>",
    "chat_provider": "opencode",
    "chat_base_url": "https://opencode.ai/inference/go",
    "chat_api_key": "$OPENCODE_API_KEY"
  }
  ```

  Use the gateway root URL, without `/anthropic` (the adapter appends it).
  The adapter sends `User-Agent: lilia/<version>` and `x-opencode-session`.
  Unit tests cover model-name passthrough and request encoding, not remote
  availability. Preserve the existing `helper_model` explicitly before changing
  `model`, since an empty helper name inherits it. Validate the merged config
  with `lilia --check-config`.

- A `retry-after` over 10 s (a used-up subscription window) is not waited out;
  the call fails and the fallbacks answer.
- The roles on `base_url` (learning, judging, summaries, sticker tagging) have
  `model.helper_fallbacks` behind them (2026-10-22):
  `provider::Chain` (`provider/fallback.*`) is itself a provider that tries
  each in turn, keeping an attempt's output until it succeeds. A primary that
  hangs instead of failing still uses up the call's deadline.

Web search (2026-10-22): `search_web` no longer depends on the API host. The
engines in `search.engines` (`search/`: DeepSeek's `/v1/tools/search`,
Tavily, Exa; one JSON POST each, 10 s timeout) are all asked at once,
`search.results` of each (default 3), with a 2.5 s hedged grace window once
any engine returns non-empty hits (slow trailing engines are structurally
cancelled and drained) and merged: each engine's best first, a page two of them
found once. They fail differently (2026-10-23, ten Chinese queries:
DeepSeek's had the fresh Chinese news and posts but duplicates and stale
pages, Exa's the official pages but less of what was posted this week), so
one engine answering alone gave worse results on four of ten. Each call is
recorded in `llm_calls` as `search:<kind>` with no tokens (they are paid per
call). Since 2026-11-29 the merged hits (title, site, date and each engine's
summary/highlights, sanitized, capped at ~1,200 B/hit and 4,800 B total body,
and wrapped in `<untrusted_search_results>`) go
directly to the chat model without an intermediate helper digest hop. When no
engine found anything, the old path runs if `search.hosted_fallback`: a model
with only its host's hosted `web_search` tool, on `search.hosted` (DeepSeek's
or Claude's endpoint; not OpenCode). `lilia web-search <query>` asks every
configured engine and prints what each found.

## Roadmap

1. **Reply pipeline (done 2026-10-07).** Gate, debounce, model and writer,
   multi-message delivery, persona v2, replay tool.
2. **Memory (in progress).** References: MaiBot's A_Memorix and person
   profiles, and AIRI's #2748 trust labels.
   - Searchable history (done 2026-10-08, `memory/`). Allowed chats are cut
     into chunks of up to `memory.chunk_messages` messages (default 6,
     configurable), stored in `memory_chunks` with their
     search text; the model's `search_history` tool ranks them and the
     summaries (below) with `retrieval/`. `search_history` also returns up to
     4 archived pictures from its hits in relevance order (with labels
     `结果 N 的图片：` and `#row 的图片：` plus a closing note) alongside the
     text receipt, making historical `[图片]` visible for allowed chats.
   - One retrieval layer (2026-10-11, `retrieval/`), after MaiBot, OpenClaw
     and LangChain, for chunks, summaries, facts, expressions and stickers:
     - Embeddings (Qwen3-VL-Embedding-2B through qvl, the sibling OpenVINO
       service, since 2026-10-12; Qwen3-Embedding-0.6B before) live in
       `embeddings`, keyed by profile (model and input format) and the
       text's SHA-1, cached in memory. A startup backfill embeds whatever
       the current profile lacks, then drops other profiles: a model change
       heals itself.
     - Queries carry one task per corpus, inline as Qwen3-Embedding's
       `Instruct:` or as the request's `instruction` field
       (`memory.instruction_mode: "inline"` or `"field"`, qvl puts the field
       in the system turn); `"none"` omits the task and shares query cache
       entries across tasks with identical text;
       documents are bare; vectors are normalized, so similarity is a dot
       product. Stickers are embedded as text only: their pictures (2026-10-12)
       won 1 of 480 query pairs and pulled in look-alikes, and a
       cross-encoder reranker scored below plain fusion at 2–5 s a search.
     - Embedding routes ending in `/embeddings/multimodal` or `/multimodal`
       use the Volcengine Ark multimodal protocol: each text gets its own
       request, `field` mode uses `instructions` (plural), and the response
       contains `data.embedding`. Up to eight requests run concurrently,
       preserving input order; any failure stops further scheduling and fails
       the batch after in-flight requests finish. Other routes use OpenAI-style
       string batches and an indexed `data` array. A nonempty `memory.api_key`
       sends Bearer authorization; an empty key omits the header. The key,
       `embedding_model` and `embedding_url` support `$VAR` references; disabled
       memory does not require these environment variables to be set.
     - Dense (brute force) and, for chat search and stickers, BM25 over
       jieba words and Han pairs in memory (FTS5 cannot segment Chinese).
       Hot-path searches pass `embed_missing = false` (queueing missing texts
       for debounced background backfill instead of blocking turns),
       `Retriever::query()` deduplicates concurrent identical fetches
       (single-flight), and `"none"` instruction mode shares the query vector
       between recall and expression retrieval.
       Each leg ranks 4x what is wanted; RRF (k 60, 0.7/0.3) fuses them.
       The gate looks at the dense similarity; recency is a small boost;
       expressions use MMR (0.85).
   - Facts about people and herself are written through `remember` (recording
     source `message_id` and bounded `quote` provenance when resolved to a
     shown row), `update_fact` and `forget_fact`; automatic extraction is
     removed. Reads share public facts across groups and restrict private facts
     to their source chat. Explicit updates and deletions allow editing public
     facts from any group chat (preserving original scope) while keeping
     private facts strictly confined to their originating private chat.
     `Memory::active_speaker_briefs` injects compact recent facts for active
     speakers in the turn tail without embedding calls; `Memory::person_notes`
     retrieves older facts semantically when a person has more than
     `facts_per_person` facts.
   - Window summaries cover departing context, supply the cached prefix and
     automatic recall, and are searched by `search_history` alongside raw chunks
     and legacy rolling summaries. Rolling summaries are no longer generated;
     existing rows remain readable and searchable. Store reads require the kind
     explicitly.
   - Then: ranking by recency and use.
3. **lilia's own style.**
   - Expression learning (done 2026-10-07, `learn/`). Every group the
     account is in feeds an in-memory buffer; batches of 30 text-bearing lines become
     "当[情境]时，可以[说法]" patterns with counts, and the text is dropped.
     Other groups are read-only. Spoken patterns must quote their source line: each
     part of 用"…", cut at ellipses, has to occur in it. Put-downs like 区
     and 菜 count as words of their own in jieba's cut or inside rare ones
     (真菜), not inside common words like 区别 or 菜单 (2026-10-13).
     Image and face placeholders remain in learning batches as context, but media-only
     lines do not count toward the batch threshold. Fixed behaviours
     `保持沉默（stay_silent）` and `仅发表情包` may omit quotations; aliases
     such as `不接话` normalize to the silence form. Source bounds, self exclusion
     and suitability checks still apply. Each batch keeps at most one of each
     behaviour, with a relevant source; each field allows 30 Unicode code points
     and must stay on one line. Review sees sanitized, untrusted wrappers around candidates and numbered source context;
     prompts require subsequent conversation evidence, not an unfinished slice,
     to infer silence. Both behaviours use existing storage, embeddings and
     retrieval. Automatic references include at most one behaviour per turn, with guidance only
     when that example is present. References demonstrate turn-taking as well as phrasing; media
     cues also survive lexical fallback.
   - MaiBot-style learning (2026-10-09). Patterns are kept per source chat
     (`expression_groups` decides which chats share them), reviewed before
     storing with every verdict logged, and embedded. Each turn retrieves up to four expressions against the newest three
     non-self messages, using the existing sharing/review filters and semantic
     MMR retrieval (query-matched, count-weighted fallback without memory). Even a single
     learned expression is eligible. Automatic retrieval has a 750 ms deadline. A bounded, escaped reference section in the changing
     tail encourages adapting the phrasing rather than copying it; empty stores
     add nothing. `find_expressions` still retrieves up to eight on demand.
     Versioned in-memory `ExpressionCache` and `JargonCache` (plus
     `StickerSnapshot` keyed by `(sticker_version, PRAGMA data_version)`)
     avoid per-turn SQLite N+1 reads and redundant hashing. Jargon
     is mined from the same batches (lurk groups throttled via
     `lurk_batch_messages` / `lurk_min_interval_seconds`, unconfirmed
     low-count candidates pruned after `jargon_candidate_ttl_days`): each
     sighting keeps an anonymised ±3-line snippet (at most 10 per term),
     filtering out common `jieba` dictionary words
     (`dictionary_frequency >= 500`) and pure numbers
     (`ordinary_jargon_word`), and the meaning is inferred at 4, 8, 25
     and 100 sightings, with and without context; a term counts as slang
     only when the two readings differ. Schema 24 adds `jargon.scope`
     (`global` vs `group`, with `lilia jargon --classify-scope` for backfill)
     so cross-group internet slang is visible across chats without leaking
     private group inside jokes. Matched terms in the recent chat reach
     the model as a term list; `look_up_term` returns a meaning on request.
     Not ported: clustering and MaiBot's separate behaviour-learning subsystem,
     which MaiBot itself removed on 2026-10-10.
   - High-frequency terms (2026-10-09). `learn/segment.*` ports jieba's
     default `cut` (dictionary DAG plus HMM, jieba's own data embedded);
     `learn/frequency.*` ports MaiBot's word-frequency service. Batches of
     every non-excluded group keep a ranked table of their frequent words and
     phrases (top 1000; all non-ignored groups since 2026-10-26); slang that is
     also a frequent term leads the jargon notes.
   - Next: persona revisions proposed by reflection and approved by an admin,
     with every version kept.
4. **Stickers.**
   - On-demand viewing (2026-11-03; generalized to `view_image` 2026-11-30):
     deferred `view_image` through `call_tool` accepts exactly one of a sticker
     handle (`sticker: s12`) or a current message row (`message: #123` or `123`)
     for either archived stickers or ordinary chat images (including ambient
     images omitted by `decision.image_skip`). For stickers it shows current
     fields and the same contact sheet used for chat/tagging; for plain chat
     images it shows up to two archived pictures from that message, at most
     twice per reply, with no extra vision/model call. WebP is declined with a
     text receipt (the chat picture path keeps its existing small-WebP
     passthrough). Viewer validation
     re-encodes decoded pixels as PNG when transparent and JPEG otherwise;
     uncertain original bytes never reach the model. Message candidates are
     deduplicated by hash/path within each archive pass, with at most three
     distinct file attempts per view. Failed decodes skip only that path;
     another copy with the same hash remains eligible. Handle and message
     views share usable PNG/JPEG previews by hash; WebP and failures never enter
     the viewer cache. Chat picture failures use the original path's native string
     as the key, with exact string hashing and equality. UNC, drive-relative,
     extended-length Windows paths, separator spellings and `..` stay distinct;
     I/O always uses the original configured path.
     Each failure expires one minute after it is recorded, with at most 256
     entries (earliest deadline evicted first). The clock is read separately for
     each insertion, so slow passes do not shorten later failures' lifetimes.
     Expiry permits repaired files to be retried; another path with the same hash
     remains eligible. Viewers ignore chat failures, including after archive waits.
     The successful viewer and chat previews cache base64 directly under an
     88 MiB encoded-byte budget (~64 MiB raw) and 256-entry limit, clearing
     together when either limit would be exceeded. Unopened archive candidates
     remain eligible after the wait.
     If none is usable, pending archiving gets up to 500 ms before rows are
     reread, including when an earlier sticker row already failed.
     `image::for_model(bytes, max_side, max_bytes, validate_small, max_pixels)`
     keeps validation fourth and the decode budget fifth. Viewer calls use
     `true`; callers overriding only the budget (including retagging through
     `Collector::describe`) use `false, max_pixels` after the size limits.
     The default is `image::default_max_pixels` (40 Mi pixels, summed across
     GIF canvas frames); both validation and contact sheets use that budget.
     GIFs also have a 4096-frame work cap, checked during the block walk before
     decoding. Still GIF validation restores the logical background outside a
     partial first frame, including transparent canvases.
   - Learn stickers from every group the account is in (`sticker/`): the
     image (deduplicated by hash), a vision model's description and tags;
     every sticker tagged as usable is registered.
   - Pool and heat removed (2026-11-01, schema 23). There is no `max_registered`
     cap and no heat-based turnover: every sticker tagged as usable is
     `registered`, and the unused `heat` / `heat_time` columns are dropped.
     Candidate lookup still uses the embedding retriever whenever memory is
     enabled; only the no-memory fallback word-matches and fills with a uniform
     sample (matched-word count still ranks hits; ties are random). The old
     `stickers.max_registered` and `stickers.half_life_days` keys are rejected.
   - Usage (2026-10-12, after MaiBot's jargon cycle; MaiBot itself freezes
     sticker tags): each sighting, hers included, keeps an anonymised snippet
     of up to 3 lines before and 3 after (within 3 minutes) in
     `sticker_evidence`. At 3, 6, 12, 24, 48 and 96 snippets the helper model
     infers what the sticker is sent for (`prompts/sticker_usage.md`, the
     previous usage as a prior, `no_info` when unclear); the usage and its
     tags are searched and shown to the model (`｜常用于：…`). A person's
     tags stay; once edited by the model (`modified_by = 'MODEL'`), usage
     inference waits for 24 fresh snippets, then adds supported scenarios while retaining the corrected tags and usage.
   - Privacy: like jargon evidence, snippets come from every group not
     excluded. Speakers become 群友N (hers [SELF]); their names, typed
     @mentions, numbers of 5+ digits and links are scrubbed; lines are cut at
     80 code points; only the newest 12 per sticker stay, and a rejected
     sticker loses them. `lilia stickers --forget-group <id>` purges a group.
     Since 2026-10-26 non-ignored groups (`chat_stored`, outside
     `chat.ignore_groups`) also store their text lines in `messages`, while
     media archiving and vector indexing remain restricted to `chat_allowed`.
   - Tagging (2026-10-12): the prompt asks for the action (for a GIF, the
     motion) and the situations it is sent in, with no example tags (the old
     list primed 无语 onto 44% of the pool; now 16%). Sticker tagging sends
     the JPEG contact sheet instead of the raw GIF, with a prompt note that
     frames are ordered left-to-right/top-to-bottom. A person's edits
     (`modified_by = 'USER'`, from `scripts/apply_sticker_edits.py`) or the
     model's edits (`modified_by = 'MODEL'`) are never overwritten by machine
     tagging. `lilia stickers --retag --db <copy>` re-tags a copy
     so a change can be scored with `lilia retrieval --labels` first, and
     `--apply-from` copies the winning tags. `--gifs` restricts retagging to GIFs.
     For a manual retry of large animations, use
     `lilia stickers --retag --gifs --db <copy> --max-pixels 70000000`.
     This positive integer overrides the total decode pixel budget for that
     retag run (canvas width × height × frame count); the default remains
     `40 << 20` (41,943,040). Raising it increases decoding work and memory use.
     Chat and automatic sticker tagging retain the default; this flag requires
     `--retag` and cannot be combined with the other sticker maintenance modes.
   - The model sends stickers as a consumer (2026-10-11; maintenance decoupled
     from the chat hot path): `find_sticker(feeling)` shows the closest few of
     the whole pool (`retrieval/` over tags and description; word matching plus
     a uniform sample without memory), marking ones she sent within a day;
     `send_sticker(s<id>)` sends the one it picks; deferred `view_image` lets
     her inspect an unclear sticker or archived message image on demand.
     Sticker tagging, deduplication and manual curation stay in offline/CLI
     workflows (`lilia stickers`, `scripts/apply_sticker_edits.py`,
     `scripts/apply_sticker_cull.py`) rather than live chat tools. `repeat`
     resends someone's sticker (复读) by its URL.
5. **Historical cleanup notes (writer path removed 2026-10-30). Replace the ad hoc parts** (review against MaiBot `0f94cfa8`,
   2026-10-12). About a fifth of `chat/` and half the rules in `planner.md`
   and `writer.md` patch symptoms. Each change is measured in replay first.
   - Writer output (measured 2026-10-13). The scrubbers came from older
     writers and log formats. Now that they are one counted step
     (`repair_reply`), 131 replayed answers from the live writer needed no
     format repair at all (one length cap), so the `name: text` log format
     stays. Steps that never fire in the live warnings go.
   - Addressee (done 2026-10-13). It was worked out five times: planner
     prose about 你/你们, tail facts repeating `→她`, `interaction_summary`,
     `line_features`, and two writer patches. The arrows and quotes stay;
     the prior is the one derived signal (addressee recognition: Ouchi &
     Tsuboi 2016, Le et al. 2019, MPC-BERT). Measured with `--probe-db` on
     243 judge-labelled real lines: dropping the tail facts, the summary and
     most of the prose while showing the prior matched the old setup (misses
     5 of 52 against 6–9, misreads 5 against 5–6); without the prior, misses
     rose to 13. The writer path was removed on 2026-10-30. On hand labels
     (2026-10-31) the prior no longer helped the single model, and it went.
   - Planner dispatch (done 2026-10-13). An if-chain on tool names with
     per-tool counters became a table of tool handlers; silent repairs of
     planner mistakes (a self target became the newest line, a missing wait
     30 s) became receipts, and replay's `must_speak` one guard. A tool that
     was off ended the turn, and `send_sticker` and `poke` were not gated.
   - Prompt rules (done 2026-10-13). Friendliness, not pretending to know,
     the interests, the wait range and "only that line" each live in one
     place; the planner no longer offers 草/确实 as good replies. Replayed
     (about 280 replies per variant), permitting 草 primed it (8 against 0);
     naming a stock phrase as one to avoid made no clear difference either
     way. That writer prompt was removed on 2026-10-30. A/B a
     rule in replay before adding it.
   - Anti-loop guard (done 2026-11-20): stalls stop after a repeated
     non-progress call set or three consecutive failing rounds without
     progress (reset when a new human message arrives).
   - People and self facts reach the model through `look_up_person` (since
     2026-10-31, the tail hints at counts instead). `Memory::person_notes`
     retrieves older facts semantically when over `facts_per_person`, explicit
     memory tools own writes, and private-chat facts are kept out of groups.
     MaiBot (with A_Memorix) shows sectioned profiles of up to 3 people per round.
   - Smaller: both `@` mentions (`at`) and quoting (`quote`) on `reply` are
     opt-in (2026-10-26; previously she could not `@` anyone), where MaiBot
     quotes by default (its hint says for older targets). She can also react
     to a group line with `react` and recall her own message with
     `recall_own_message`.
   - Wait for more data. Whether to speak is prose rate control (fit
     P(reply) under a budget, as MaiBot's dynamic mode, or a bandit on a
     reward, as the hindsight judge gave until 2026-10-31); on 2026-10-13
     there were 85 judged replies in 14 days. Of the stacked delays,
     debounce and the image wait are mechanics
     and typing follows the length of what she says (the busy late reply,
     drawn from a hand-set range, went on 2026-10-23). But the
     friend group had 82 turn-taking gaps under 10 minutes (median 29 s,
     middle half 13–74 s) and 6 quote replies, and on 2026-10-14 49 answers
     within a live exchange showed no trend with length.
   - Keep: delivery and typos, the planner history and caching, edges and
     quotes, explicit facts, the jargon and sticker usage cycles, the
     retriever core, privacy scrubbing.

Not planned now: server-management tools, art feeds.

## MCP tools

`mcp/` owns opt-in stdio servers. Startup discovery runs concurrently with chat;
a cold turn has no external tools. It negotiates 2025-11-25 (also accepting
2025-06-18 and 2025-03-26), lists up to eight pages, and snapshots allowed
`mcp__server__tool` definitions per turn. They appear in `call_tool`'s compact
catalog rather than as top-level tools; `find_tools` returns their unchanged raw
schemas (at most 8 KiB). An oversized server description is shortened and marked
when needed to keep the full schema within the receipt bound. Inner calls go through the same manager for both
Anthropic and OpenCode. Server allow/deny lists and chat IDs constrain
exposure. Calls have a 20-second deadline, three-call and 24,000-byte turn
budgets, and an 8,000-byte framed result cap. Two consecutive failures hide a
server on subsequent turns until reconnect succeeds, and a call to a hidden tool
receives an unavailable receipt. Dead children restart with
backoff capped at 60 seconds. Shutdown kills process trees. Stderr is drained,
redacted for configured environment values, and rate-limited at debug level.
HTTP, subscriptions, image blocks, and MCP server mode are deferred.

## Scratch scripts

`run_script`, deferred through `call_tool`, accepts `language` (`python` or
`shell`) and `code` (at most 16 KiB), twice per turn. Each chat keeps files in
`<data_dir>/workspace/<chat-type>-<chat-id>`, mounted as `/workspace`.
The tool requires Linux, `/usr/bin/bwrap`, `/usr/bin/prlimit`, and a kernel
that permits Bubblewrap's unprivileged namespaces. Unsupported hosts refuse
execution; sandbox setup failures return stderr without an unsandboxed retry.
Python uses `/usr/bin/python3` with isolated mode; shell uses `/bin/sh`.

The sandbox exposes `/usr`, `/bin` and the library directories read-only,
private process/device namespaces and only the current chat's writable directory.
The root and proc mounts are read-only. Home directories, configuration,
databases and host environment secrets are absent; the environment is replaced
with a fixed PATH, locale, HOME and TMPDIR. All namespaces are unshared,
including networking; capabilities are dropped and a new session prevents
terminal access. The service needs a non-root account. Bubblewrap's PID
namespace and parent-death handling contain descendants; cancellation and the
12-second wall deadline kill the process group. Runtime limits bound CPU (10s),
address space (128 MiB per process), data segment (64 MiB), file size (8 MiB), open descriptors (64),
processes (64 per real user), and disable core dumps. Root execution is refused;
user and network namespaces are mandatory. A libseccomp filter denies socket,
socketpair, io_uring_setup, and memfd_create for all address families; missing seccomp support fails
closed. At most two scripts run globally, with one run per workspace.
Scripts write into a 32 MiB tmpfs seeded from a read-only workspace snapshot.
After successful sandbox completion, at most 24 MiB and 256 regular files are
validated and persisted; symlinks and special files are not persisted. A failed
wrapper or wall timeout leaves the previous snapshot intact. Replay and database
probes disable scripts. This also requires Python 3 and libseccomp.so.2.
Stdout and stderr drain concurrently and each retain at most 4 KiB, with exit,
signal, timeout and truncation fields in the receipt. No host shell interpolation
is used to launch the sandbox. PowerShell and Windows execution are not offered.

`test-chat` exercises the refusal path when Bubblewrap is missing. To exercise
actual Linux execution without a system installation, set `LILIA_TEST_BWRAP`
to an absolute path to a trusted Bubblewrap binary when running that test.
This override is read by the test executable only; chat tool arguments cannot
select the sandbox executable. The execution tests cover calculations,
persistent workspace writes, both streams and nonzero exits, absolute and
symlink/traversal write denial, hidden host files/environment, output flooding,
and the wall deadline with a sleeping descendant.

## Google generateContent providers

`model.provider` accepts `google` (AI Studio) and `google-vertex` (Vertex AI).
Both use buffered `generateContent` responses, delivering validated completed
items through the provider callbacks. Text, inline images, function declarations,
function calls/results, and Gemini thought signatures survive the tool loop.
HTTP 429 and 5xx use the shared retry policy and existing fallback chains.

For AI Studio, set `base_url` to `https://generativelanguage.googleapis.com`;
the client appends `/v1beta/models/{model}:generateContent`. For Vertex Express,
use `https://aiplatform.googleapis.com`; it appends
`/v1/publishers/google/models/{model}:generateContent`. For standard Vertex, use
`https://aiplatform.googleapis.com/v1/projects/PROJECT/locations/global`.
A full `projects/.../publishers/google/models/...` model resource also works
with a `/v1` base URL. A base URL containing a path is treated as the API prefix.

`api_key` supplies `x-goog-api-key`; `model.bearer: true` instead sends it as
an OAuth Bearer token. Fallback endpoints have their own `bearer` setting when
they provide their own key. The client resolves auth on each attempt; embedding
callers may provide an `AuthResolver` that refreshes OAuth tokens. Configuration
uses the existing environment-secret mechanism and does not refresh static tokens.

Optional `model.service_tier` and each fallback's `service_tier` are passed as
`serviceTier` at the request root for AI Studio; omit them for the default tier.
Vertex generateContent ignores this setting and sends no service-tier field. For a Vertex
primary with an AI Studio flex backup, set the backup's provider, base URL,
API key, model, and `service_tier: "flex"`. A fallback with no tier inherits
`model.service_tier`. Service availability and billing eligibility are determined
by Google, not by this setting. For Gemini 3/4, `reasoning_effort` maps to
uppercase `thinkingLevel` values `MINIMAL`, `LOW`, `MEDIUM`, or `HIGH`;
`thinkingBudget` is never sent, and explicit `thinking: false`
(`thinkingBudget: 0` without an effort) maps to `thinkingLevel: "LOW"` so
models never silently fall back to default high thinking. **Gemini 4 caveats
(verified live 2026-11-30):** Gemini 4 generation models (e.g. `gemini-4-neon`)
do **not** support `thinkingLevel: "MINIMAL"` (the API rejects it with HTTP 400
`INVALID_ARGUMENT`); the lowest valid level is `LOW`. Furthermore, `thinkingLevel`
is part of Gemini 4's implicit prefix-cache partition key—switching between
`LOW`, `MEDIUM`, and `HIGH` across turns yields `cachedContentTokenCount = 0`
(full cache miss), so per-turn dynamic `thinkingLevel` routing should not be
used on Gemini 4; keep one fixed level (e.g. `LOW`) per chat endpoint. Gemini 2.5 and
earlier use only `thinkingBudget`: efforts minimal/low/medium/high map to
0/1024/8192/24576 tokens, and `thinking: false` without an effort maps to
zero. Optional `media_resolution` / `chat_media_resolution` (`low`, `medium`,
`high` or `MEDIA_RESOLUTION_*`) sets `generationConfig.mediaResolution` when
configured (omitted by default), and per-image `ImagePart::media_resolution`
emits `Part.mediaResolution.level` (`{"level": "MEDIA_RESOLUTION_*"}`) on
individual `inlineData` parts for Google and Vertex endpoints (ignored by
non-Google providers). Direct clients can provide
`ClientOptions::thinking` and `ClientOptions::media_resolution`;
the encoder normalizes levels and removes fields incompatible with the model
generation. Unknown model names follow the older budget convention.

Empty text parts are skipped; requests whose `contents` are empty or do not
both start and end with a `user` turn fail pre-HTTP with
`ErrorCode::INVALID_REQUEST` (request-intrinsic, never tripping
`FallbackBreaker`). Google 400 `INVALID_ARGUMENT` errors reporting that the
input token count exceeds the limit are classified as `CONTEXT_EXHAUSTED`,
triggering `chat/turn.cpp`'s single-retry force-trim context recovery path.

## Gemini Decisions API (`decision`)

When `decision.enabled` is true, `google_decision::Client` calls Google's
Decisions API (`POST /v1beta/decisions`, model `gemini-decision-1`, zero output
tokens) or OpenCode Go's SystemOne route (`/systemone/v1/systemone`,
`provider: "opencode"`), chained through `provider::DecisionChain` with
`decision.fallbacks` and a shared `FallbackBreaker` across chat and learning.
Every call is logged in `llm_calls` with `output_tokens = 0` and fails open
to the existing generative path on transport/protocol error or timeout.

Five stages are supported (each independently toggleable or invoked by CLI):

1. **`jargon_compare`** (`decision.jargon_compare`, purpose
   `decision:jargon_compare`): scores a single `noul` question (`is_similar`)
   comparing the context-inferred meaning against the word-only meaning;
   `p(similar) >= decision.jargon_similar_threshold` (default `0.5`) marks the
   term as an ordinary word.
2. **`review`** (`decision.review`, purpose `decision:review`): sends the
   sanitized `<untrusted_review_items>` and optional `<untrusted_source_context>`
   once as shared prefill with one parallel `choice` question per candidate
   (normal expressions vs behavioural items use tailored rejection criteria and
   thresholds `review_keep_threshold = 0.5`, `review_behaviour_threshold = 0.65`),
   recording structured rejection reasons in `expression_reviews`.
3. **Unaddressed group speaking gate** (`decision.speaking_gate`, purpose
   `decision:gate`, `chat/gate.*`): runs before embedding pre-flight and the
   generative chat loop **only** on unaddressed group turns outside the
   gate-bypass window (`!called && !bypass_eligible && !must_speak`, where
   `decision.gate_bypass_window_seconds` defaults to `120` s to match Gemini
   implicit cache warmth, decoupled from `chat.active_window_seconds = 300` s
   for pacing/`unsure` handling; `0` never bypasses). Inside the bypass window,
   pure sticker-only or other-directed-only batches still run through the gate
   instead of bypassing straight to the chat model. Sends up to 18 recent lines
   (marking new lines `[NEW]`, plus up to 2 archived images of new lines when
   `decision.gate_images` is true) with parallel questions `should_engage`
   (`noul`), `addressee` (`choice`: `to_lilia`, `group`, `others`, `closing`),
   and `mid_burst` (`noul`).
   - If `mid_burst >= decision.gate_mid_burst_threshold` (default `0.75`) and
     not already clearly non-target chatter, pauses once for
     `decision.gate_mid_burst_wait_seconds` (default `4` s, waking early on
     `@`/reply) and re-evaluates.
   - Drops silently (`planner_turns.tool = "gate_silent"`, ignored by
     `restore_records`) only under a recall-first rule:
     `p(to_lilia) < decision.gate_to_her_guard` (default `0.20`) AND either
     `p(should_engage) < decision.gate_silent_threshold` (calibrated default
     `0.30`) or (`addressee` in `{others, closing}` and
     `p(should_engage) < decision.gate_non_target_threshold`, default `0.45`).
   - Optional zero-chat-model fast actions (`decision.gate_fast_actions`,
     default `false`; `gate_react_threshold = 0.75`,
     `gate_repeat_threshold = 0.75`) piggyback `fast_action`, `react_emoji`,
     and (on 2+-person repeat chains, with commitment-word guardrail)
     `should_repeat` onto the gate call, directly executing `set_msg_emoji_like`
     (`gate_react`) or sending the repeated text (`gate_repeat`) without waking
     the main chat model (`restore_records` ignores both synthetic entries).
   - Optional tail gating (`decision.tail_gating`, default `false`;
     `tail_sticker_threshold = 0.35`, `tail_jargon_inline_threshold = 0.50`)
     piggybacks `need_stickers` and `inline_jargon` on `decision:gate` (or runs
     standalone `decision:tail_gate` concurrently in Round-0 `when_all` for
     called/bypassed group turns) to suppress unnecessary
     `<untrusted_sticker_candidates>` injections (and skip sticker embeddings
     when gated off) and inline concise jargon definitions directly into
     `TurnTail` when relevant.
   - All called (`@`, reply, alias), private, eligible gate-bypass-window, and
     `must_speak` turns bypass the gate with zero added latency.
4. **Adaptive per-image media resolution** (`decision.image_resolution`, default
   `false`; purpose `decision:image_resolution`, plus piggybacked `img_res_*`
   questions on `decision:gate`): classifies still inline chat images into
   `"high"` (`MEDIA_RESOLUTION_HIGH`, when `p(needs_high_resolution) >=`
   `decision.image_resolution_high_threshold`, default `0.35`, for dense/small
   text screenshots or critical fine detail) vs `"medium"`
   (`MEDIA_RESOLUTION_MEDIUM`, for ordinary photos and clear memes). Animated
   GIF contact sheets stay `"high"` without a decision call; unaddressed turns
   running `speaking_gate` with `gate_images` piggyback image resolution
   questions onto the same shared-prefill gate call at zero extra image tokens;
   remaining unclassified window images run in parallel with Round-0 embedding
   preflight (up to 4 newest unique `sha1`s, failing open to `"high"`). Results
   are cached by `sha1` in `PictureCache` and frozen per row in
   `ChatState::FrozenRow` so historical prefixes stay immutable for Gemini
   implicit caching.
5. **Historical jargon scope classification** (`lilia jargon --classify-scope`,
   purpose `decision:jargon_scope`): classifies unclassified single-group slang
   into `global` vs `group` in parallel batches of 20.
