# Desktop PR-watch scheduler and wake consumer

## Scope and notification policy

The desktop starts the scheduler explicitly from `src/ui/main.cpp`. Constructing
an unrelated `AppState` in a test or embedding application does **not** invoke
`gh`. The worker calls the opt-in four-argument `run_due_pr_watches(..., true)`;
the original one-/three-argument core APIs retain their non-journaling behavior.

| `PrWatchEventKind` | Visible result | Autonomous agent policy |
| --- | --- | --- |
| `ChecksFailed` | Toast with PR, check details, thread, and any `stop_reason` | Durable wake prompt in the addressed thread |
| `NewComment` (comments and reviews) | Toast with comment/review details and thread | Durable wake prompt in the addressed thread |
| `MergeConflict` | Toast with conflict details and thread | Durable wake prompt in the addressed thread |
| `Merged`, `Closed` | Toast and final `notification_only` receipt | **Notification only**; no prompt |
| `PollError` | Operational toast plus final `notification_only` receipt | **Notification only**; no prompt |

Missing/archived threads, `Event::id`/`thread_id` mismatches, stale runtime cwd,
and project mismatches produce a visible `route_error` notification. They never
fall back to the active thread and never create a replacement thread. A route
error is final for that event; fix the route and create a new watch for future
notifications rather than expecting an old error receipt to retry autonomously.

Project routing accepts an exact normalized match to the session cwd, its
declared `repo`, or its worktree `repo_root`/`worktree_path`. Broad parent/child
path guessing is deliberately not allowed.

## Scheduling and operational surfacing

- `run_due_pr_watches` and `gh` run only on the scheduler worker, never on the
  UI thread. The core's 30-second command timeout still applies.
- The default delay after a sweep/recovery finishes is 1000 ms (minimum 50 ms).
  Lock contention uses the clean `skipped` result and a 2500 ms retry delay
  (minimum 100 ms). There is no per-AppState overlapping sweep.
- Skips update counters/status without becoming poll failures. Repeated skip,
  file, outcome, and delivery toasts are throttled by signature; status retains
  the latest non-empty `file_errors` and `outcomes` and 32 operational messages.
- Every `file_errors` entry is surfaced. Every `outcome.ok == false` is surfaced
  as a poll/operational error. Every non-empty `record.stop_reason` is surfaced,
  including successful failed-check/conflict/terminal detections.
- `AppState` destruction stops and joins the worker before runtime/store/window
  teardown. A worker already inside `gh` finishes that call and persists its
  result, so teardown can wait up to the core's 30-second timeout. Delivery-lock
  acquisition is nonblocking on worker, recovery, and UI paths; a contended peer
  causes a later-sweep retry rather than an unbounded teardown wait. The worker
  captures no `AppState` or `PlatformWindow` pointer.

## Exactly-once delivery model

There are four distinct durable states; none is treated as a second consumption
path:

1. **Core journal.** With `desktop_pending=true`, each event is appended to
   `PrWatchRecord::desktop_pending_events` in the same atomic JSON replacement
   as the poll snapshot/dedup/revision update. Thus a crash after the core commit
   but before userspace mirroring cannot erase the event. The sweep result carries
   the record generations already read under the lock, avoiding a second blocking
   recovery list. The original sweep overload leaves this journal empty and omits
   the new JSON fields.
2. **Frontend outbox.** The worker mirrors each core event through a local
   `EventQueue`, then writes `$GREENCODE_HOME/pr-watch-desktop/events/<sha256>.json`
   before exposing it to the UI queue. The SHA256 is `pr_watch_event_key(event)`:
   a versioned canonical kind/thread/message/full-JSON identity. Core-journal
   entries are replayed into this outbox after successful, non-skipped sweeps.
3. **Final receipt.** UI consumption takes the nonblocking interprocess
   `.delivery.lock`. `pending` transitions exactly once to `delivered`,
   `notification_only`, or `route_error`. For an autonomous event, `delivered`
   means **the durable queue marker and receipt exist**, not that
   `send_prompt`/a provider succeeded. A second desktop consumer draining the
   same event sees the final receipt and emits no second toast or wake. Receipts
   are mode 0600 under a mode 0700 directory and survive restart.
4. **Wake marker.** Autonomous prompts begin with
   `[greencode-pr-watch-event:<64-lowercase-hex>]`. The marker is saved in the
   addressed thread's durable queue **before** the receipt becomes final and is
   removed only after `UserMessageCommitted`. Transcript markers make retry
   idempotent. Startup removes only queue copies whose exact marker is already in
   a persisted user message; it never rewrites transcript messages.

Core entries are acknowledged with revision-checked, idempotent
`ack_pr_watch_desktop_events` only after the frontend receipt is final.
Acknowledgement is nonblocking for the desktop; contention/CAS conflicts retry on
a later sweep. Ordinary public save/mutate operations must preserve the journal
exactly and cannot erase it. New records cannot seed journal entries, routing
changes require a drained journal, and removal fails while entries are pending.
Removing a drained watch does not delete frontend receipts.

### Restart cases

- Core committed, no frontend outbox: core-journal replay recreates the outbox.
- Outbox pending, no wake: UI recovery consumes it once.
- Queue marker saved, receipt not final: recovery verifies/reuses the same marker
  rather than appending another prompt.
- User message committed, queue marker/receipt cleanup interrupted: transcript
  reconciliation suppresses a duplicate send and removes only the stale queue copy.
- Final receipt exists, core acknowledgement interrupted: the final receipt
  suppresses duplicate consumption and a later nonblocking ack retries.
- Final autonomous receipt exists but its queue marker is not committed: restart
  preserves the marker without an automatic duplicate send. A later explicit
  non-cancelled Done on the addressed runtime is the recovery path.

## Queue and runtime behavior

- Delivery resolves the exact `thread_id` and validates `project_path` against
  fresh session metadata. It uses that thread's existing/`ensure_runtime` runtime,
  never `active_session_id` as a destination and never changes navigation.
- An idle thread starts a wake only when its marker is at the queue front. Earlier
  ordinary user prompts retain order and are not popped, edited, or erased.
- A running thread receives a durable queued follow-up, not a steer. After `Done`,
  a front PR marker may start on its addressed background runtime; ordinary user
  queues retain the existing focused-thread-only drain behavior. If committed-marker
  cleanup exposes a different stacked marker, `Done` redispatches it through the
  guarded PR path. An independent pre-pop guard prevents either marker from ever
  falling through as raw ordinary user text.
- If automatic start fails, the durable prompt remains queued and a visible error
  explains that no other thread was used. There is no tight automatic resend loop.
  A later explicit non-cancelled Done may retry once; committed transcript markers
  are re-checked before every send and after cleanup failures, preventing duplicates.
- Real user/PR work drains before an armed Goal on the focused, non-draft runtime.
  Cancelled Done drains nothing. A front marker that cannot start leaves later
  work queued; explicit Delete is the escape hatch.
- Queued-strip Send/Steer/Edit/Recall refuse PR markers rather than treating them
  as ordinary prompts. Delete alone removes a marker explicitly and releases its
  bookkeeping after durable removal. This remains fail-closed even when scheduler
  startup failed or no scheduler Book exists.
- Queue/metadata changes use `AgentSession::mutate_queue` in
  `state_mu_ -> SessionStore mutation` order. Latest-metadata cleanup changes only
  the relevant queue entries. Transcript bytes and unrelated metadata/drafts/messages
  are not rewritten. Full transcript reads use stable mtime/size snapshots outside
  the agent locks; the generation is revalidated before the queue write. Session
  meta saves use same-directory `mkstemp` files (0600 from birth), preserve an
  existing file's mode, honor read-only write checks, then fsync, close, and
  atomically rename so a failed save leaves the previous generation intact.

## Limits and operational notes

- A watch can hold at most 256 core-pending events. Reaching the cap fails that
  poll visibly without saving its new snapshot/dedup/events or dropping prior
  entries. The previous generation is saved with exponential backoff (1 s doubling
  to 30 s, never shorter than the watch interval) and cap failures count toward
  `max_consecutive_errors`. Acknowledgement frees space and a later sweep re-detects
  the same new work. Delayed/retrying UI events rotate behind other work instead of
  blocking the entire outbox.
- Frontend receipts are intentionally **not evicted automatically**: eviction
  would weaken replay deduplication. They grow one small file per distinct event
  and require deliberate operator retention/cleanup policy. Outbox corruption is
  reported in place and is never automatically quarantined or overwritten.
- Exactly-once refers to durable consumption/receipt and wake creation. A process
  crash at the precise instruction after a final receipt but before displaying a
  transient toast can suppress that toast; the durable receipt (and any durable
  wake) remains consistent. Toasts are not a durable notification inbox.
- A crash after a final autonomous receipt but before automatic `send_prompt`
  leaves the already-durable queued prompt for user/queue recovery rather than
  risking a duplicate autonomous send.
- The reserved marker is visible in the automated user prompt. Marker-like text
  quoted later in an ordinary prompt is ignored; only byte-zero, exact 64-hex
  markers control wake behavior.
- Schedulers share the process-wide core home selection. Tests use one isolated
  home per scenario, fake `gh` only, unknown providers for failure paths, and a
  local fake CLI for successful user/PR/Goal ordering. No real network/providers
  are used. Different isolated homes must not be used concurrently in one process.
- This is desktop-only. A separate `serve` wake consumer and an external/system
  scheduler remain outside this patch. No live GitHub validation was performed.
