# Frame pacing

The presenter shows more pictures without running the game faster. Its code is in
`framework/game/presenter*`.

## The world always steps 30 times a second

Too much of the game counts frames to find and fix every case, so only the pictures get faster.
During a step, the engine's global frame length must also be 1/30 s, not just the value passed to
the world's update.

A picture is drawn between the last two steps and never predicts the next one. Presentation must
not change gameplay state. Anything it changes to draw a picture must be put back, or be something
the game overwrites before reading it.

## Raising the frame limit isn't enough

The game starts with `rhi.SyncInterval` at 2. In an emulator test, it stayed at 30 with the fixed rate off and
the limit at 60, and reached 60 only when the interval was 1.

NVN also checks `r.VSync`: with VSync on, interval 0 still waits for one refresh. Set the limit,
interval and VSync together, as `presenter.cpp` does.

## Keep paying back the rounding

The clock rounds a frame close to a multiple of 1/120 s, so that pictures fall at even points
between steps. It then pays back the difference a little each frame. That looks unnecessary, but
the measured rate at a 60 FPS cap was 59.5 frames a second, and without the payback the world ran 0.8% slow.

## What new code and ports must handle

- **Jumps.** Framework code that teleports, pools or reuses an actor must call `presenter_cut`.
  The distance check misses short jumps, which would show as a slide.
- **Widgets that count frames.** If a listed widget hook fails, the limit stays at 30. A widget
  nobody listed has no such protection and runs too fast. Check for new ones in every port,
  including counters in Blueprints, which haven't been fully checked.
