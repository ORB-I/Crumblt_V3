# GUI renderer manual / visual checklist (M5)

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
- **World-space GUI** (BillboardGui/SurfaceGui offscreen FBO) is planned for M6.
- Renderer/canvas state: batched world-space display list, scissor clipping per
  clip rect; confirms ≤64 draw calls typical (1 draw call in the perf fixture).
