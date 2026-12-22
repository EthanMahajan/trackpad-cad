(() => {
  "use strict";

  const DEBUG_ZOOM = false;
  const PINCH_BASE_SCALE = 20.0;
  const PINCH_MAX_DELTA = 180.0;

  // ============================================================================
  // 1. Settings & Response Curve (mirrors cad::GestureSettings & SpeedCurve)
  // ============================================================================

  const DEFAULT_SETTINGS = Object.freeze({
    enabled: true,
    mousePreset: "onshape", // "onshape" | "solidworks" | "fusion"
    defaultAction: "orbit", // "orbit" | "pan" (Shift performs the other)
    orbitGain: 1.0,
    panGain: 1.0,
    zoomGain: 1.0,
    invertOrbitX: false,
    invertOrbitY: false,
    invertPanX: false,
    invertPanY: false,
    invertZoom: false,
    responseStyle: "motivity", // "linear" | "motivity" | "smoothstep" | "natural" | "capped_power"
    responseMidpoint: 1.0,
    responseGrowth: 1.0,
    responseLimit: 1.5,
  });

  const MOUSE_PRESETS = Object.freeze({
    onshape: {
      orbit: { button: 2, buttons: 2, ctrlKey: false, shiftKey: false },
      pan: { button: 1, buttons: 4, ctrlKey: false, shiftKey: false },
    },
    solidworks: {
      orbit: { button: 1, buttons: 4, ctrlKey: false, shiftKey: false },
      pan: { button: 1, buttons: 4, ctrlKey: true, shiftKey: false },
    },
    fusion: {
      orbit: { button: 1, buttons: 4, ctrlKey: false, shiftKey: true },
      pan: { button: 1, buttons: 4, ctrlKey: false, shiftKey: false },
    },
  });

  /**
   * Mirrors cad::speed_multiplier in src/gesture_engine.cpp.
   * Evaluates a smooth sensitivity multiplier from normalized speed.
   */
  function speedMultiplier(curve, speed) {
    if (curve.style === "linear" || curve.limit <= 1.0) {
      return 1.0;
    }
    const minimum = 1.0 / curve.limit;
    if (speed <= 0) {
      return minimum;
    }
    const ratio = speed / curve.midpoint;
    if (curve.style === "capped_power") {
      return Math.min(curve.limit, Math.max(minimum, Math.pow(ratio, curve.growth)));
    }
    if (curve.style === "natural") {
      const ramp = -Math.expm1(-Math.log1p(minimum) * Math.pow(ratio, curve.growth));
      return minimum + (curve.limit - minimum) * ramp;
    }
    const logLimit = Math.log(curve.limit);
    const normalized = (curve.growth * Math.log(ratio)) / logLimit;
    if (curve.style === "smoothstep") {
      const t = Math.min(1.0, Math.max(0.0, 0.5 + normalized / 3.0));
      return Math.exp(logLimit * (2.0 * t * t * (3.0 - 2.0 * t) - 1.0));
    }
    // Motivity: logarithmically symmetric sensitivity with Raw Accel tanh shape.
    return Math.exp(logLimit * Math.tanh(normalized));
  }

  class SettingsStore {
    constructor(onChange) {
      this.current = { ...DEFAULT_SETTINGS };
      this.onChange = onChange;
      this._load();
      this._listen();
    }

    _load() {
      if (!chrome?.storage?.sync) return;
      chrome.storage.sync.get(DEFAULT_SETTINGS, (items) => {
        if (chrome.runtime.lastError) return;
        this.current = { ...DEFAULT_SETTINGS, ...items };
        if (this.onChange) this.onChange(this.current);
      });
    }

    _listen() {
      if (!chrome?.storage?.onChanged) return;
      chrome.storage.onChanged.addListener((changes, area) => {
        if (area !== "sync") return;
        let updated = false;
        for (const [key, change] of Object.entries(changes)) {
          if (key in DEFAULT_SETTINGS) {
            this.current[key] = change.newValue;
            updated = true;
          }
        }
        if (updated && this.onChange) {
          this.onChange(this.current);
        }
      });
    }
  }

  // ============================================================================
  // 2. Onshape Canvas Driver (synthetic Pointer/Mouse/Wheel dispatch)
  // ============================================================================

  const DRAG_IDLE_TIMEOUT_MS = 55;
  const CONTEXT_MENU_SUPPRESS_MS = 150;
  const EDGE_RECENTER_MARGIN_PX = 50;
  const SYNTHETIC_POINTER_ID = 1;

  // Track synthetic WheelEvents dispatched by this driver so the capture-phase
  // wheel listener never intercepts our own zoom events.
  const syntheticWheelEvents = new WeakSet();

  class OnshapeCanvasDriver {
    constructor(getSettings) {
      this.getSettings = getSettings;
      this.activeDrag = null; // { mode: "orbit"|"pan", canvas, x, y, preset }
      this.idleTimer = null;
      this.lastDragEndTime = 0;
      this.isDispatchingSyntheticWheel = false;
      this._moveSuppressorsAttached = false;
      this._onSuppressMove = this._onSuppressMove.bind(this);
    }

    isDragging() {
      return this.activeDrag !== null;
    }

    shouldSuppressContextMenu() {
      return (
        this.isDragging() ||
        performance.now() - this.lastDragEndTime < CONTEXT_MENU_SUPPRESS_MS
      );
    }

    /**
     * Unified navigation entry point for any input adapter (macOS trackpad
     * wheel adapter today, or a future native macOS WebSocket adapter).
     *
     * @param {{ drag: "none"|"orbit"|"pan", dx: number, dy: number, zoomDelta: number, canvas: HTMLCanvasElement, clientX: number, clientY: number }} cmd
     */
    applyNavigation(cmd) {
      if (!cmd.canvas || !cmd.canvas.isConnected) {
        this.cancel();
        return;
      }

      if (cmd.drag === "none") {
        if (this.activeDrag) {
          this.endDrag();
        }
        if (cmd.zoomDelta !== 0) {
          this._dispatchZoom(cmd.canvas, cmd.clientX, cmd.clientY, cmd.zoomDelta);
        }
        return;
      }

      // If switching between orbit and pan (or switching canvases), end the
      // previous drag cleanly before starting the new one.
      if (
        this.activeDrag &&
        (this.activeDrag.mode !== cmd.drag || this.activeDrag.canvas !== cmd.canvas)
      ) {
        this.endDrag();
      }

      if (!this.activeDrag) {
        this._startDrag(cmd.drag, cmd.canvas, cmd.clientX, cmd.clientY);
      }

      if (cmd.dx !== 0 || cmd.dy !== 0) {
        this._moveDrag(cmd.dx, cmd.dy);
      }

      this._resetIdleTimer();
    }

    cancel() {
      if (this.idleTimer !== null) {
        clearTimeout(this.idleTimer);
        this.idleTimer = null;
      }
      if (this.activeDrag) {
        this.endDrag();
      }
    }

    endDrag() {
      if (this.idleTimer !== null) {
        clearTimeout(this.idleTimer);
        this.idleTimer = null;
      }
      if (!this.activeDrag) {
        this._detachMoveSuppressors();
        return;
      }

      const { canvas, x, y, preset } = this.activeDrag;
      try {
        if (canvas && canvas.isConnected) {
          this._dispatchPointerAndMouse("up", canvas, x, y, {
            button: preset.button,
            buttons: 0,
            ctrlKey: preset.ctrlKey,
            shiftKey: preset.shiftKey,
          });
        }
      } finally {
        this.activeDrag = null;
        this.lastDragEndTime = performance.now();
        this._detachMoveSuppressors();
      }
    }

    _attachMoveSuppressors() {
      if (this._moveSuppressorsAttached) return;
      window.addEventListener("pointermove", this._onSuppressMove, {
        capture: true,
        passive: false,
      });
      window.addEventListener("mousemove", this._onSuppressMove, {
        capture: true,
        passive: false,
      });
      this._moveSuppressorsAttached = true;
    }

    _detachMoveSuppressors() {
      if (!this._moveSuppressorsAttached) return;
      window.removeEventListener("pointermove", this._onSuppressMove, { capture: true });
      window.removeEventListener("mousemove", this._onSuppressMove, { capture: true });
      this._moveSuppressorsAttached = false;
    }

    _onSuppressMove(e) {
      // Block real OS cursor movement during a synthetic drag so lifting a
      // finger or tiny jitter cannot snap the camera back to the drag origin.
      if (this.activeDrag && e.isTrusted) {
        e.stopImmediatePropagation();
        e.preventDefault();
      }
    }

    _startDrag(mode, canvas, anchorX, anchorY) {
      const settings = this.getSettings();
      const presetGroup = MOUSE_PRESETS[settings.mousePreset] || MOUSE_PRESETS.onshape;
      const preset = presetGroup[mode];

      // Always initialize the virtual cursor at the real incoming cursor position.
      this.activeDrag = { mode, canvas, x: anchorX, y: anchorY, preset };
      this._attachMoveSuppressors();
      try {
        this._dispatchPointerAndMouse("down", canvas, anchorX, anchorY, preset);
      } catch (err) {
        this.activeDrag = null;
        this._detachMoveSuppressors();
        throw err;
      }
    }

    _recenterDrag(rect) {
      if (!this.activeDrag) return;
      const { canvas, x, y, preset } = this.activeDrag;

      // Release at the current virtual position, move (vx, vy) to canvas center,
      // and immediately re-acquire without dispatching a pointermove/mousemove.
      this._dispatchPointerAndMouse("up", canvas, x, y, {
        button: preset.button,
        buttons: 0,
        ctrlKey: preset.ctrlKey,
        shiftKey: preset.shiftKey,
      });

      const centerX = rect.left + rect.width * 0.5;
      const centerY = rect.top + rect.height * 0.5;
      this.activeDrag.x = centerX;
      this.activeDrag.y = centerY;

      this._dispatchPointerAndMouse("down", canvas, centerX, centerY, preset);
    }

    _moveDrag(dx, dy) {
      if (!this.activeDrag) return;
      const { canvas, preset } = this.activeDrag;
      const rect = canvas.getBoundingClientRect();
      if (rect.width <= 0 || rect.height <= 0) {
        this.cancel();
        return;
      }
      const margin = this._effectiveMargin(rect);

      const nextX = this.activeDrag.x + dx;
      const nextY = this.activeDrag.y + dy;

      // Virtual cursor re-centering: if the virtual pointer moves into the edge
      // margin, release and re-start at the canvas center. Apply the next delta
      // on the following event rather than emitting a jump move.
      const nearLeft = nextX <= rect.left + margin && dx < 0;
      const nearRight = nextX >= rect.right - margin && dx > 0;
      const nearTop = nextY <= rect.top + margin && dy < 0;
      const nearBottom = nextY >= rect.bottom - margin && dy > 0;
      if (nearLeft || nearRight || nearTop || nearBottom) {
        this._recenterDrag(rect);
        return;
      }

      this.activeDrag.x = nextX;
      this.activeDrag.y = nextY;

      this._dispatchPointerAndMouse("move", canvas, nextX, nextY, {
        button: -1,
        buttons: preset.buttons,
        ctrlKey: preset.ctrlKey,
        shiftKey: preset.shiftKey,
      });
    }

    _effectiveMargin(rect) {
      return Math.min(EDGE_RECENTER_MARGIN_PX, rect.width * 0.25, rect.height * 0.25);
    }

    _resetIdleTimer() {
      if (this.idleTimer !== null) {
        clearTimeout(this.idleTimer);
      }
      this.idleTimer = setTimeout(() => {
        this.idleTimer = null;
        this.endDrag();
      }, DRAG_IDLE_TIMEOUT_MS);
    }

    _dispatchPointerAndMouse(phase, canvas, clientX, clientY, state) {
      const screenX = window.screenX + clientX;
      const screenY = window.screenY + clientY;
      const pointerButton = phase === "move" ? -1 : state.button;
      const mouseButton = phase === "move" ? 0 : state.button;

      const common = {
        bubbles: true,
        cancelable: true,
        composed: true,
        view: window,
        clientX,
        clientY,
        screenX,
        screenY,
        buttons: state.buttons,
        ctrlKey: state.ctrlKey,
        shiftKey: state.shiftKey,
        altKey: false,
        metaKey: false,
      };

      const pointerType = `pointer${phase}`;
      const mouseType = `mouse${phase}`;

      canvas.dispatchEvent(
        new PointerEvent(pointerType, {
          ...common,
          button: pointerButton,
          pointerId: SYNTHETIC_POINTER_ID,
          pointerType: "mouse",
          isPrimary: true,
          width: 1,
          height: 1,
          pressure: state.buttons > 0 ? 0.5 : 0,
        })
      );

      canvas.dispatchEvent(
        new MouseEvent(mouseType, {
          ...common,
          button: mouseButton,
        })
      );
    }

    _dispatchZoom(canvas, clientX, clientY, deltaY) {
      const legacyWheelDelta = Math.round(-deltaY * 3);
      const wheelEvent = new WheelEvent("mousewheel", {
        bubbles: true,
        cancelable: true,
        composed: true,
        view: window,
        clientX,
        clientY,
        screenX: window.screenX + clientX,
        screenY: window.screenY + clientY,
        deltaX: 0,
        deltaY,
        deltaZ: 0,
        deltaMode: 0,
        wheelDelta: legacyWheelDelta,
        wheelDeltaY: legacyWheelDelta,
        ctrlKey: false,
        shiftKey: false,
        altKey: false,
        metaKey: false,
      });

      // Ensure legacy wheelDelta / wheelDeltaY are set even if the constructor ignores them.
      for (const prop of ["wheelDelta", "wheelDeltaY"]) {
        if (wheelEvent[prop] !== legacyWheelDelta) {
          try {
            Object.defineProperty(wheelEvent, prop, {
              value: legacyWheelDelta,
              configurable: true,
            });
          } catch (_) {
            // Ignore if non-configurable in this browser.
          }
        }
      }

      syntheticWheelEvents.add(wheelEvent);
      try {
        this.isDispatchingSyntheticWheel = true;
        canvas.dispatchEvent(wheelEvent);
      } finally {
        this.isDispatchingSyntheticWheel = false;
      }
    }
  }

  // ============================================================================
  // 3. macOS Trackpad Input Adapter (capture-phase wheel & safety lifecycle)
  // ============================================================================

  class MacTrackpadWheelAdapter {
    constructor(driver, getSettings) {
      this.driver = driver;
      this.getSettings = getSettings;
      this.lastEventTime = 0;

      this._onWheel = this._onWheel.bind(this);
      this._onContextMenu = this._onContextMenu.bind(this);
      this._onKeyDown = this._onKeyDown.bind(this);
      this._onCancel = this._onCancel.bind(this);

      window.addEventListener("wheel", this._onWheel, { capture: true, passive: false });
      window.addEventListener("contextmenu", this._onContextMenu, { capture: true });
      window.addEventListener("keydown", this._onKeyDown, { capture: true });
      window.addEventListener("blur", this._onCancel);
      document.addEventListener("visibilitychange", this._onCancel);
    }

    _isViewportCanvas(el) {
      return el instanceof HTMLCanvasElement && el.width > 0 && el.height > 0;
    }

    _findLargestCanvas() {
      let best = null;
      let bestArea = 0;
      for (const c of document.querySelectorAll("canvas")) {
        const rect = c.getBoundingClientRect();
        const area = rect.width * rect.height;
        if (area > bestArea) {
          bestArea = area;
          best = c;
        }
      }
      return best;
    }

    _normalizePixels(e) {
      let scale = 1.0;
      if (e.deltaMode === WheelEvent.DOM_DELTA_LINE) {
        scale = 16.0;
      } else if (e.deltaMode === WheelEvent.DOM_DELTA_PAGE) {
        scale = 400.0;
      }
      return {
        dx: e.deltaX * scale,
        dy: e.deltaY * scale,
      };
    }

    _onWheel(e) {
      // Never intercept untrusted or our own synthetic zoom WheelEvents.
      if (!e.isTrusted || this.driver.isDispatchingSyntheticWheel || syntheticWheelEvents.has(e)) {
        return;
      }

      const settings = this.getSettings();
      if (!settings.enabled) {
        return;
      }

      // Hit-test only the element directly under the pointer. Leave the
      // Feature tree, toolbars, modals, and browser chrome untouched.
      const target = document.elementFromPoint(e.clientX, e.clientY);
      if (!this._isViewportCanvas(target)) {
        if (this.driver.isDragging()) {
          this.driver.cancel();
        }
        return;
      }

      e.preventDefault();
      e.stopPropagation();

      const now = performance.now();
      const dtSec =
        this.lastEventTime > 0 ? Math.min(0.1, Math.max(0.001, (now - this.lastEventTime) / 1000)) : 0.016;
      this.lastEventTime = now;

      const { dx: rawDx, dy: rawDy } = this._normalizePixels(e);
      const curve = {
        style: settings.responseStyle,
        midpoint: settings.responseMidpoint,
        growth: settings.responseGrowth,
        limit: settings.responseLimit,
      };

      // macOS pinch-to-zoom arrives as wheel events with ctrlKey === true.
      if (e.ctrlKey) {
        // Flush any pending pan/orbit drag before zooming so Onshape doesn't
        // cancel or snap the drag state mid-zoom.
        if (this.driver.isDragging()) {
          this.driver.endDrag();
        }

        const zoomSpeed = Math.abs(rawDy) / (dtSec * 60.0);
        const mult = speedMultiplier(curve, zoomSpeed);
        // Onshape zooms out on positive wheelDelta (+120) and macOS pinch spread
        // sends negative deltaY, so negate by default for natural pinch-to-zoom.
        const zoomSign = settings.invertZoom ? 1.0 : -1.0;
        const rawScaled = rawDy * PINCH_BASE_SCALE * settings.zoomGain * mult * zoomSign;
        const zoomDelta = Math.max(-PINCH_MAX_DELTA, Math.min(PINCH_MAX_DELTA, rawScaled));
        const zoomTarget = this._isViewportCanvas(target) ? target : this._findLargestCanvas();

        if (DEBUG_ZOOM) {
          console.debug("[TrackpadCAD][Zoom]", {
            ctrlKey: e.ctrlKey,
            rawDeltaY: e.deltaY,
            scaledDeltaY: zoomDelta,
            wheelDelta: Math.round(-zoomDelta * 3),
            target: zoomTarget,
          });
        }

        this.driver.applyNavigation({
          drag: "none",
          dx: 0,
          dy: 0,
          zoomDelta,
          canvas: zoomTarget,
          clientX: e.clientX,
          clientY: e.clientY,
        });
        return;
      }

      // Two-finger drag: classify as orbit or pan based on user preference & Shift.
      const primary = settings.defaultAction === "pan" ? "pan" : "orbit";
      const secondary = primary === "orbit" ? "pan" : "orbit";
      const mode = e.shiftKey ? secondary : primary;

      const rawMag = Math.hypot(rawDx, rawDy);
      const normalizedSpeed = rawMag / (dtSec * 400.0);
      const mult = speedMultiplier(curve, normalizedSpeed);

      const gain = mode === "orbit" ? settings.orbitGain : settings.panGain;
      const invertX = mode === "orbit" ? settings.invertOrbitX : settings.invertPanX;
      const invertY = mode === "orbit" ? settings.invertOrbitY : settings.invertPanY;

      // Negate raw wheel deltas so dragging fingers moves/rotates naturally
      // with the trackpad rather than scrolling a page.
      const dx = -rawDx * gain * mult * (invertX ? -1.0 : 1.0);
      const dy = -rawDy * gain * mult * (invertY ? -1.0 : 1.0);

      this.driver.applyNavigation({
        drag: mode,
        dx,
        dy,
        zoomDelta: 0,
        canvas: target,
        clientX: e.clientX,
        clientY: e.clientY,
      });
    }

    _onContextMenu(e) {
      if (this.driver.shouldSuppressContextMenu()) {
        e.preventDefault();
        e.stopPropagation();
      }
    }

    _onKeyDown(e) {
      if (e.key === "Escape" && this.driver.isDragging()) {
        this.driver.cancel();
      }
    }

    _onCancel() {
      this.driver.cancel();
    }
  }

  // ============================================================================
  // 4. Bootstrap
  // ============================================================================

  let driver = null;
  const store = new SettingsStore((nextSettings) => {
    if (!nextSettings.enabled && driver) {
      driver.cancel();
    }
  });

  driver = new OnshapeCanvasDriver(() => store.current);
  new MacTrackpadWheelAdapter(driver, () => store.current);
})();
