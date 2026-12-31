# GUI renderer manual / visual checklist (M5 / M6)

Automated coverage lives in `tests/tests.cpp` (blocks 14a/14b) and the golden
display-list dump `tests/golden/gui_display_list_basic.json`
(regenerate with `CRUMBLT_UPDATE_GUI_GOLDEN=1`).

## Automated evidence (run every M5/M6 change)

- [x] Display-list golden file matches (`crumblt-tests`, block 14a).
- [x] Headless layout/runtime/input tests 12a–12i, 13a, 13b, 14a, 14b green.
- [x] Perf benchmark: 500 elements + 50 texts ≤ 2 ms CPU, typical draw calls
      ≤ 64 (last run: ~0.29–0.46 ms avg, 1350 primitives, 1 draw call).
- [x] Renderer draw-call counting + cached/missing image counters unit-tested.
- [x] Studio headless GUI console/Play block (`commands=ok, play=ok`).

## Manual / visual checklist (Qt OpenGL client, legacy SDL client, Studio Play Mode)

These require a real window and have NOT yet been visually inspected in the
M5 headless run — tick them when launching a GUI build:

- [ ] **Alpha/compositing:** semi-transparent BackgroundTransparency over the
      world; overlapping translucent frames blend correctly; CanvasGroup
      group transparency composites as one alpha layer.
- [ ] **Rounded corners / borders:** CornerRadius (all four corners / per-corner),
      BorderSizePixel + BorderColor3, border follows rounded corners.
- [ ] **Clipping:** ClipsDescendants clips children (and nested clips);
      scrolling frame content is clipped to its inner rect.
- [ ] **Scroll:** ScrollingFrame CanvasPosition scrolls children; scrollbar
      thumb (if drawn) tracks content extent; wheel input over the frame scrolls it.
- [ ] **Text:** bitmap font glyphs legible from 8px to large sizes; alignment
      (Left/Right/Center, Top/Center/Bottom); word wrap; LineHeight;
      rich text <b>/<i>/<u>/<color>/<br/>/<font> renders distinctly; truncated
      text ends cleanly; TextScaled/TextWrapped paths.
- [ ] **TextBox:** caret is drawn at the end of the text when focused (current
      renderer has no caret blink, selection highlight or IME preedit — see
      limitations); placeholder text; ClearTextOnFocus.
- [ ] **Images:** ImageLabel/ImageButton load whitelisted assets; tint
      (ImageColor3/Transparency) applies; ScaleType Stretch/Slice/Tile/Fit;
      missing/invalid asset shows placeholder without crashing; no remote URL fetch.
- [ ] **Ordering:** ZIndex/DisplayOrder layering matches the editor preview;
      multiple ScreenGuis stack in order; Ignore/Pass/Stop mouse filter routing
      matches hit-test expectations.
- [ ] **Studio edit preview / guides:** device preset frame (16:9, 4:3, phone
      portrait, 1080p, 1440p), 5% safe-area guide, selected element outline and
      anchor cross line up under DPI scaling (100% and HiDPI), Guides toggle works.
- [ ] **Studio Play input:** clicks activate buttons/hover works/cursor changes
      to pointing hand; wheel scrolls; TextBox typing, Tab/Shift+Tab, Enter,
      Backspace, Esc release focus; keys still drive the character when no
      TextBox is captured.
- [ ] **Overlay coexistence:** existing client Session/chat/join overlays and
      Studio gizmos/overlays draw above ScreenGui and are not offset or clipped
      by the GUI pass; GUI pass does not clear/blend into the world incorrectly.
- [ ] **Ray-traced quality tier:** a GUI room loads, renders and accepts input
      with the ray-traced tier enabled (no crash, no regression).
- [ ] **Hot reload:** script-owned GUI is recreated on Play reload with room
      ScreenGuis intact; no flicker or leftover owned nodes after Stop.

## M6 world-space GUI (BillboardGui / SurfaceGui)

### Automated evidence (M6)

- [x] World model tests 15a: class ids/names, `gui_class_is_world`, container
      rules (direct PlayerGui/StarterGui child only), reparent/JSON nesting
      rejection, independent ScreenGui vs world count limits, property defaults
      and validation (MaxDistance, Face/SizingMode rounding + range rejection,
      PixelsPerStud clamp, LightInfluence clamp, string truncation, class-only
      props rejected), canvas default `Size`/`CanvasSize` values.
- [x] World layout tests 15b: `compute_world_layout` (world root entry,
      Enabled gating, clipping), `gui_world_canvas_size` (Billboard scale vs
      256x128 + offsets, Surface FixedSize vs 1024 + offsets, PixelsPerStud vs
      face studs, 1..4096 clamp), `build_world_gui_display_list` node ids,
      clip rects and glyph primitives.
- [x] World serialization tests 15c: JSON round-trip, tampered nesting
      rejected, room `ui` embed/from_json/strip, StarterGui apply + respawn +
      script-owned survival.
- [x] Luau tests 15d: `Enum.Face`, `Enum.SizingMode`, `Instance.new` world
      root default, `IsA` (GuiBase2d/LayerCollector true, GuiObject false),
      property get/set, enum type/range errors, document assertions.
- [x] Studio Qt (`build/qt`) rebuilt with world props/palette/picker;
      `crumblt-studio --headless` completes with the same GUI counters and
      manifest hash `291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700`.

### Manual / visual checklist — world-space (needs a real window, not yet done)

- [ ] **BillboardGui:** plaque stays camera-facing, sized `canvas_px / 64`
      studs, anchored at the adornee (entity centre or Head), `StudsOffset`
      along camera right/up and `ExtentsOffsetWorldSpace` along world XZ,
      readable text at distance.
- [ ] **SurfaceGui faces:** all six `Face` orientations (Front/Back/Left/Right/
      Top/Bottom) show the canvas upright on the expected face with no mirror
      or rotation error; `PixelsPerStud` canvases fill the face; FixedSize
      canvases scale onto the face; no z-fighting at `+0.002` stud offset.
- [ ] **Depth/order:** normal world quads are depth-tested against the world
      and sorted back-to-front; `AlwaysOnTop` draws over geometry in
      `DisplayOrder` order; `MaxDistance` culls and fades over the last 10%
      (AlwaysOnTop billboards skip culling/fade; `MaxDistance=0` unlimited).
- [ ] **FBO/GL state:** rendering world GUIs does not break post-processing,
      overlays, viewport/scissor or subsequent world draws; premultiplied
      alpha edges blend cleanly; canvases > 2048 px downscale without crash.
- [ ] **Client and Studio Play/edit:** world GUIs appear in the Qt client, the
      legacy SDL client, Studio edit mode (StarterGui) and Studio Play
      (PlayerGui), including respawn (ResetOnSpawn) and script-created world
      GUIs.
- [ ] **Respawn/hot reload:** script-owned world GUIs are removed on stop/hot
      reload and recreated without leftover quads.

## Known limitations / gaps to check when fixing visual issues

- **Font:** built-in 3x5 bitmap font (CC0) atlas; no TrueType font atlas yet.
  Rich-text bold is a second offset glyph pass, italic is a top-edge skew and
  underline is a rule primitive — approximations, not true glyph variants.
- **Corners/borders:** CornerRadius is a 4-band staircase approximation per
  corner with solid quads (no SDF/AA); Border draws four straight quads and
  does not follow rounded corners.
- **TextBox:** caret renders at end of text when focused, no blink timer, no
  selection highlight, no IME preedit; mouse drag selection not routed.
- **Scrollbars:** ScrollingFrame scrolls via wheel/API `CanvasPosition`; no
  scrollbar thumb is drawn.
- **World-space GUI (M6):** display-only — pointer/wheel input and hit
  testing into BillboardGui/SurfaceGui canvases are not routed (buttons and
  TextBoxes inside them do not receive input); each enabled world GUI creates
  and deletes its own FBO+texture every frame (no cache-while-unchanged);
  `LightInfluence` is stored but does not modulate canvas brightness;
  non-Windows builds stub `GuiRenderer::draw_world` to return 0; no viewport
  gizmo for world containers in Studio.
- Renderer/canvas state: batched display list per ScreenGui/world canvas,
  scissor clipping per clip rect; confirms ≤64 draw calls typical (1 draw call
  in the perf fixture) plus one world draw batch per visible world GUI.
