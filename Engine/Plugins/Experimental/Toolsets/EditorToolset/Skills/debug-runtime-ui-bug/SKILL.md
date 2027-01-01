---
name: debug-runtime-ui-bug
description: "Debug a runtime UI bug from a ticket or repro steps: reproduce it in PIE, classify it (missing, layout, stale, wrong content, focus/gamepad, timing, duplicate, softlock, z-order), gather live evidence and explain the root cause and the fix. Triggers on: UI bug, widget not showing, focus lost, UI not updating, softlock."
---

## Goal
Take a UI bug report (ticket text or repro steps), reproduce it in PIE, and return:
  1. The bug bucket: one primary, plus any secondary ones.
  2. Runtime evidence: what the tools showed when the bug happened.
  3. The root cause as a chain: gameplay or state event -> UI system decision -> visible symptom.
  4. The fix: the asset or source file and function to change, the change, and why it removes
     the cause. Add a content workaround when there is one.
  5. Confidence, and what would confirm anything left unverified.
"Could not reproduce" is a valid result if you list what you tried and what state you checked.

This skill diagnoses bugs. Do not edit source or save assets. Writes to the live PIE session
(activating widgets, setting properties, injecting input) are only for testing hypotheses.

Toolsets: CommonUIToolset, UMGDebuggerSubsystem, WidgetFinderSubsystem, WidgetExecutorSubsystem,
SlateDebuggerSubsystem, WidgetStaticAnalysisToolset, an MVVM inspector toolset if one is
registered, plus the editor (PIE), cheats, console and logs toolsets. Use describe_toolsets for
signatures.

---

## 1. Intake and classification
If you only have a ticket key and cannot read the ticket, ask for its summary and repro steps.
Extract: the screen or HUD element; the gameplay trigger (respawn, purchase, tab switch, phase
change, pickup); the input device and any device switch; platform, resolution, split-screen,
language; whether it is intermittent.

Classify by mechanism, not by wording.
| Bucket | Typical wording | Question to answer |
|---|---|---|
| Missing / not displayed | doesn't appear, blank, disappears | Which step in the widget's existence failed? |
| Layout | overlap, cropped, misaligned, safe zone, black bars, grows | Which slot or size rule produced this geometry? |
| Stale | doesn't update, lingers, stays after | Did the data change, and was the widget told? |
| Wrong content | [PH], wrong icon/name/value, X instead of Y | Where does the displayed value come from? |
| Focus / gamepad / glyphs | unreachable, focus lost, D-pad vs stick, wrong prompt | Who set focus last, and what did CommonUI intend? |
| Timing | briefly, flickers, one frame, out of sync | In what order did the events happen? |
| Duplicates | twice, double, spam-click opens many | Who created the second instance? |
| Softlock | can't back out, stuck, no input | Who owns input now? |
| Z-order | behind, covered, on top of | Which layer or paint order won? |

---

## 2. Arm before reproducing
Recorders only capture while running, and CommonUI tools fail without PIE. Order: start PIE ->
start the WidgetFinder service -> start the recorders for the bucket -> reproduce -> stop the
recorders (their buffers stay queryable) -> inspect.
- Widget lifetime log (UMGDebuggerSubsystem): missing, stale, duplicates, timing. Turn on
  invalidation capture only for stale or timing bugs, and filter tightly when you query: a HUD
  invalidates every frame.
- CommonUI event log: anything inside menus or activatables. Turn on callstacks when you need to
  know who activated or deactivated a widget.
- Focus recording (SlateDebuggerSubsystem): focus and navigation. Keep callstacks on, because
  they name the code that set focus.
- MVVM binding recording, if an MVVM inspector toolset is registered: stale or wrong content in
  views with viewmodels.
- Slate invalidation log: stale, timing and layout bugs. Set
  `SlateDebugger.Invalidate.bLogInvalidatedWidget 1`, then run `SlateDebugger.Invalidate.Start`.
  Each invalidation logs a LogSlateDebugger line naming the invalidator, the invalidated widget,
  and the root and widget reasons. Narrow it with
  `SlateDebugger.Invalidate.SetInvalidateWidgetReasonFilter` (Layout, Paint, Volatility,
  ChildOrder, RenderTransform, Visibility), because an unfiltered HUD floods the log. Read it with
  the logs toolset.
Reach game state with cheats and console commands instead of playing to it. `DebugCreatePlayer 1`
adds a split-screen player. If the console tool routes to a Python executor, wrap commands in
unreal.SystemLibrary.execute_console_command with the PIE world.

## 3. Reproduce
- Locate widgets with WidgetFinder (read the query grammar first if you don't know it). Each
  result carries a Ref for the WidgetExecutor tools. Use its wait tool to wait for UI to
  appear or disappear instead of polling.
- Drive input with WidgetExecutor: Click, PressKey (gamepad keys such as Gamepad_DPad_Down,
  Gamepad_FaceButton_Bottom), AnalogInput, Type, touch. For spam-click bugs, call Click or
  PressKey several times in a row. To hold a key as on a keyboard, give PressKey repeat.intervalSeconds
  and a durationSeconds longer than repeat.delaySeconds (0.5 by default): its repeats are not
  separate presses.
  Read each call's Result: Refused means nothing was sent, and its ErrorMessage says why.
- CommonUI switches to gamepad mode only on a gamepad key press. Stick input alone never switches
  it, and focus outlines only draw in gamepad mode. Press one gamepad key before testing
  navigation; click or press a keyboard key to switch back for device-switch bugs.
- Screenshot the viewport when the bug shows. Screenshots miss one-frame bugs, so rely on the logs
  for those.

## 4. Inspect when the bug shows
- WidgetFinder query: visible flag and the on-screen rect (DPI-scaled, desktop space).
- WidgetFinder query of the viewport subtree, under(ref(q_12)), with the focused, enabled,
  localwidth and localheight fields: focus, disabled state and the local, unscaled size.
  Collapsed and Hidden widgets keep their rows with visible false, so add visible(true) to see
  only what is drawn.
- WidgetFinder UMG fields on the same query (umgname, umgclassname, umgassetname,
  umgsrcobjpath): the UWidget, its class and the Widget Blueprint that declares it. A query does
  not return them by default, so name them in the request's fields list.
  umgsrcobjpath is the UWidget's object path: pass it as {"refPath": path} to ObjectTools
  list_properties/get_properties to read Visibility, RenderOpacity, Slot, Text and similar. The
  names between each .WidgetTree_0. in it are the user widgets that own the widget, and the
  umgisin field lists their classes. umgisa lists the widget's own class and its parents, so
  umgisa(UserWidget) or umgisa(CommonButtonBase) finds widgets by kind.
- These fields are empty on the Slate widgets a UMG widget builds inside itself.
  innermost(and(has(ref(q_12)), umgname(*))) finds the UMG widget that owns one, and
  and(has(ref(q_12)), umgisa(UserWidget)) lists the user widgets it is displayed in.
- HitTest(ref, grid > 1): whether pointer input reaches the widget, and what covers it.
- CommonUI: activatable tree (active root, leafmost, paint layers, invalid nodes), focus state
  (actual vs desired focus, in active root or not), input routing state, active action bindings.
  The tree visualization overlay plus a Screenshot gives a picture of all of it.

---

## 5. Bucket playbooks

### Missing / not displayed
Check these steps in order and stop at the first one that fails:
  1. Constructed? Look for the class in the lifetime log. A missing event only proves nothing
     entered the hierarchy while recording: a widget created before recording started, or
     allocated but never shown, records nothing. Rule those out first, then conclude the create
     or push never ran: find the code that should create it (layer push, UI extension point, game
     feature action, HUD owner) and the condition that blocked it.
  2. Still alive? A Destructed soon after means respawn, a phase change or a layer clear took it
     out of the hierarchy (NativeDestruct). Garbage collection is not observed, so a widget that
     was collected without ever being removed shows no Destructed event.
  3. Displayed and activated? Look for a stack showing a different widget (DisplayedWidgetChanged)
     or an activatable that was pushed but never activated.
  4. Visible? Check Visibility on the widget and on every ancestor in the UserWidget chain,
     RenderOpacity, and color alpha.
  5. Has screen area? Check for zero size (empty text, unloaded brush, zero SizeBox), an
     off-screen position, or a clipping parent.
  6. Covered? See Z-order.
Common causes: visibility driven by an event that fired before the widget subscribed, with no
initial sync on construct; built before replicated data arrived and never rebuilt; soft brush or
class not loaded; created for player 0 in split-screen.

### Layout
- Compare the widget's rect with its parent's and the viewport. Read the slot (anchors,
  alignment, offsets, padding, Fill vs Auto, ZOrder) and any SizeBox, ScaleBox or SafeZone
  ancestors.
- Recreate the conditions: resize the window to the reported aspect ratio, add a split-screen
  player, set long or RTL text through the Text property. `Slate.ShowClipping 1` draws clip
  rects.
- Common causes: anchors left at top-left; Fill vs Auto; text without wrap or min/max width;
  SafeZone missing or applied twice; ScaleBox on a whole panel; a clipping parent. A widget that
  grows or shrinks usually has content-driven desired size and no fixed SizeBox.

### Stale / fails to update or clear
First decide whether the data changed and the UI missed it, or the data never changed.
- MVVM view: if an MVVM inspector toolset is registered, run its view diagnosis first, then read
  the viewmodel values and write one. If the UI updates, the data source was stale; if it
  doesn't, the binding is broken. Without the toolset, use the Widget Blueprint connection map
  (unconnected or misconfigured rows) and read the viewmodel object through ObjectTools.
- No Invalidated or Rebuilt event after the state change means nothing told the widget. The
  Slate invalidation log confirms it at the Slate level: no line naming the widget after the
  change means a missing invalidation, and the logged reason tells you whether a Paint
  invalidation was sent where Layout or Visibility was needed.
- Delegates: unbound on deactivate or destruct and not rebound when the widget is reused (CommonUI
  stacks and list entries reuse widgets), or still bound to the old pawn or PlayerState after a
  respawn.
- Invalidation: the value reached Slate without an invalidation (InvalidationBox or RetainerBox
  caching, a non-attribute setter). The invalidation toggle test in section 7 proves it.
- Doesn't clear: the removal is tied to an event this flow never fires (cancel, death, leaving
  the match), or a pooled widget isn't reset.

### Wrong content
- Read the live value, then trace it back: TraceWidgetPropertyOverrides on the property, the
  binding in the connection map, then the viewmodel or data row behind it.
- [PH] or placeholder text: the designer default was never overwritten (the binding didn't run or
  its source was null), or a data row or localization fell back.
- Right kind of data from the wrong instance: a recycled list entry showing the previous item, a
  viewmodel bound to the wrong player or item, or async icon loads finishing out of order.

### Focus, gamepad navigation, input glyphs
- Compare actual Slate focus with the leafmost activatable's desired focus target, and check
  whether focus is inside the active root.
- Run ReconstructFocusPath on the widget that wrongly got focus, or on the last widget focused
  before focus was lost. The cause (Navigation, SetDirectly, Mouse, Cleared) plus the callstack
  names the code. FocusRedirected in the CommonUI log means CommonUI pulled focus back.
- For static navigation rules and the class chain, also apply the widget navigation analysis
  skill.
- Common causes: desired focus target null, collapsed or not built yet at activation (the focus
  is refused and nothing retries); auto-restore picking a removed widget; a modal that isn't
  flagged modal, so focus escapes; an input-method change re-applying focus to the wrong root; no
  explicit SetFocus after a visibility swap; hit-test-grid navigation landing on a collapsed
  widget.
- Glyphs: check the active bindings and routing state (current input type, locks, thrashing). A
  wrong glyph means the binding resolved for the other input type, a mapping context is missing,
  or the widget doesn't refresh on InputMethodChanged.

### Timing / one-frame
All three event logs carry FrameCounter. Merge the CommonUI timeline, the lifetime log and the
focus timeline on it and find the pair that happened in the wrong order. Common causes: shown
before its data arrives, so defaults paint for a frame; visibility set in Construct and corrected
a tick later; show and hide driven from two sources; stack transitions (TransitioningChanged);
cooldown UI driven by local prediction while gameplay waits for the server.

### Duplicates
Look for Constructed events without matching Destructed for one class, Activated twice, or two
tree nodes. Common causes: create or push on every event without checking for an existing
instance; a delegate added in Construct (which runs every time the widget is re-added) and never
removed; an async push with no input block while it loads, so a second click pushes again.

### Softlock
Check the routing state: active input mode, whether game input can be processed, an input config
left behind by a widget that is gone, the viewport or controller ignoring input, mouse capture.
In the tree, look for a leafmost with no back handler or an invalid node. In the bindings, check
whether any back action is reachable. Test with DeactivateWidget on the stuck leaf or
RefreshActiveRootFocus; if input comes back, the flow never deactivated it. Common causes: an
error or cancel branch skips the deactivate; RemoveFromParent instead of deactivation, so the
router keeps the widget's input config; the only exit button is collapsed or disabled.

### Z-order / layering
HitTest names the widget on top; the tree carries PaintLayer per activatable, and the overlay
draws in paint order. Common causes: viewport or canvas ZOrder, overlay child order, a push to
the wrong layer stack, a HUD widget added after a menu.

### Crashes
Live tools help only when the crash reproduces; otherwise work from the callstack (the crash
diagnostics skill covers reading crash reports and the logs around them). Known Slate
signatures: DrawSlateRenderBatch (check for a brush resource freed or swapped while a draw
referencing it is queued), FShapedGlyphSequence (BiDi/complex text; reproduce by setting Arabic
text), UPanelWidget::RemoveChild (removal during iteration or during the owner's teardown).

---

## 6. From runtime finding to source
- WidgetFinder's umgassetname and umgassetpath name the Widget Blueprint.
  TraceWidgetPropertyOverrides on it lists every static
  write to a property (graph nodes, defaults, bindings) and which one wins. The connection map
  shows unconnected or misconfigured bindings and event hookups.
- Logger callstacks (Activated/Deactivated, FocusReceived) name the C++ caller. WidgetFinder's
  src field gives the file and line where a Slate widget was created (empty in Test and Shipping).
- Read the code, then name the function and the exact change. A fix that only changes the symptom
  (for example forcing Visibility) is a workaround; say so.

## 7. Prove the cause before naming the fix
Change one thing in the live session, observe, then revert it:
- Set Visibility on the live widget. If it then looks right, the bug is in whatever drives
  visibility, not in layout or construction.
- ActivateWidget, DeactivateWidget or RefreshActiveRootFocus. If focus lands correctly after a
  refresh, activation focus ran before its target was ready.
- Write the viewmodel value (MVVM inspector) to split stale data from a broken binding.
- `Slate.EnableGlobalInvalidation 0`, `Slate.EnableInvalidationPanels 0`,
  `Slate.EnableRetainedRendering 0`: if the symptom goes away, an invalidation is missing.
  `Slate.InvalidationRoot.VerifyHittestGrid 1` logs collapsed widgets that still hold hit-test
  cells.
- Lock the input type to isolate device-switch bugs.

## 8. Clean up
Stop the recorders and the Slate debuggers (`SlateDebugger.Invalidate.Stop`,
`SlateDebugger.Event.Stop`), turn off the overlay and highlights, remove input type locks, call
ReleaseHeldInput, revert property writes and cvars, stop the WidgetFinder service, and stop PIE
if you started it. Never save assets.

## 9. Report
Bucket(s) -> Repro (steps actually run; reproduced yes/no) -> Evidence (trimmed tool output) ->
Root cause chain -> Fix (file or asset, function, change; workaround if any) -> Confidence and
what would confirm it.

---

## Gotchas
- PIE is not a packaged build. The editor re-arranges widget paths live, so RTL geometry bugs
  can reproduce in PIE and not packaged, or the reverse. Editor DPI differs from device DPI. For
  console- or mobile-only bugs, approximate with touch, gamepad keys and window size, and say
  what was approximated.
- Name-substring matching (CommonUI control tools, logger filters) can hit the wrong instance.
  Verse and UIFramework UMG widgets share FNames across outers, so many buttons can share one
  name. Confirm identity by class and owner. Code that looks widgets up by FName picks the first
  match, which is itself a bug pattern.
- Slate refuses SetFocus on a widget that is not visible or not in the tree, and nothing is
  logged by default. Run `SlateDebugger.Event.Start` before reproducing, and the refusal shows
  up as a LogSlateDebugger warning.
- List views recycle entry widgets. Stale or wrong content in a list is often an entry that
  doesn't reset its state when it gets a new item.
- A collapsed widget can keep a live hit-test cell after a child-order change inside an
  invalidation root, so hover, click or navigation lands on something invisible.
