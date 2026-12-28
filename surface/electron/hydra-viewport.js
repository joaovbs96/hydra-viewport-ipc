'use strict';
// <hydra-viewport>: shows the frames of a producer and sends it the pointer, the wheel and the keys. Needs preload.js.
// Attributes: viewport-id, the `id` of its SurfaceHost ('main' without it); render-size="<width>x<height>", a fixed size for the
// frames; alpha, which lets the page show through where a frame is transparent. The README describes its events.
(() => {
  const sheet = new CSSStyleSheet();
  sheet.replaceSync(`
    :host { display: block; position: relative; overflow: hidden; background: #000; }
    :host([alpha]) { background: transparent; }
    .surface { position: absolute; inset: 0; outline: none; touch-action: none; }
    canvas { width: 100%; height: 100%; display: block; }
  `);

  const RESIZE_DELAY_MS = 80;  // a window that is being resized does not restart the render at every step
  // hvp::InputKind of the producer library, and the bits of hvp::Event::mods.
  const DOWN = 1, UP = 2, MOVE = 3, WHEEL = 4, KEY_DOWN = 5, KEY_UP = 6, LEAVE = 7;
  const mods = (e) => (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0);

  class HydraViewport extends HTMLElement {
    static observedAttributes = ['alpha', 'render-size'];

    status = null;  // the last one
    #handle = null;  // of the registration in preload.js, while the element is in the page
    #surface;
    #view;  // the size of the frames, and the pixel ratio
    #box = [0, 0];  // the size of the element in pixels of the screen
    #unwatch;

    connectedCallback() {
      const root = this.shadowRoot || this.attachShadow({ mode: 'open' });
      root.adoptedStyleSheets = [sheet];
      // The surface takes the events: preload.js replaces a canvas whose WebGL context is lost for good.
      this.#surface = document.createElement('div');
      this.#surface.className = 'surface';
      this.#surface.tabIndex = 0;
      const canvas = document.createElement('canvas');
      this.#surface.append(canvas);
      root.replaceChildren(this.#surface);
      if (!window.hydraViewport) { this.#setStatus({ state: 'no-preload' }); return; }
      this.#box = [this.clientWidth * devicePixelRatio, this.clientHeight * devicePixelRatio];
      this.#view = this.#measure();
      this.#handle = window.hydraViewport.register({
        id: this.getAttribute('viewport-id') || 'main',
        canvas,
        view: this.#view,
        visible: !document.hidden,
        alpha: this.hasAttribute('alpha'),
        onStatus: (status) => this.#setStatus(status),
        onFrame: (frame) => this.dispatchEvent(new CustomEvent('nv-frame', { detail: frame })),
        onApp: (bytes) => this.dispatchEvent(new CustomEvent('nv-app', { detail: { bytes } })),
      });
      this.#watch();
      this.#listen();
    }

    disconnectedCallback() {
      if (!this.#handle) return;
      this.#unwatch();
      this.#handle.detach();
      this.#handle = null;
    }

    attributeChangedCallback(name) {
      if (!this.#handle) return;
      if (name === 'alpha') this.#handle.setAlpha(this.hasAttribute('alpha')); else this.#updateView();
    }

    // Bytes, or a text, which goes as UTF-8.
    sendApp(data) {
      if (this.#handle) this.#handle.sendApp(typeof data === 'string' ? new TextEncoder().encode(data) : data);
    }

    #setStatus(status) {
      this.status = status;
      this.dispatchEvent(new CustomEvent('nv-status', { detail: status }));
    }

    // ------------------------------------------------------------------ size and visibility
    #measure() {
      const fixed = /^(\d+)x(\d+)$/.exec(this.getAttribute('render-size'));
      if (fixed) return { width: Number(fixed[1]), height: Number(fixed[2]), dpr: 1 };
      const [width, height] = this.#box.map((size) => Math.max(1, Math.round(size)));
      return { width, height, dpr: devicePixelRatio };
    }

    #updateView() {
      this.#view = this.#measure();
      this.#handle.setView(this.#view);
    }

    #watch() {
      let timer = 0;
      const resize = new ResizeObserver(([{ devicePixelContentBoxSize: [box] }]) => {
        this.#box = [box.inlineSize, box.blockSize];
        clearTimeout(timer);
        timer = setTimeout(() => this.#updateView(), RESIZE_DELAY_MS);
      });
      resize.observe(this, { box: 'device-pixel-content-box' });
      let inView = true;
      const update = () => this.#handle.setVisible(inView && !document.hidden);
      const intersection = new IntersectionObserver((entries) => { inView = entries.at(-1).isIntersecting; update(); });
      intersection.observe(this);
      document.addEventListener('visibilitychange', update);
      this.#unwatch = () => {
        clearTimeout(timer);
        resize.disconnect();
        intersection.disconnect();
        document.removeEventListener('visibilitychange', update);
      };
    }

    // ------------------------------------------------------------------ input
    #listen() {
      const surface = this.#surface;
      const send = (event) => { if (this.#handle) this.#handle.input(event); };
      const pointer = (kind, e, more) => {
        const r = surface.getBoundingClientRect(), { width, height } = this.#view;
        const x = (e.clientX - r.left) / r.width * width, y = (e.clientY - r.top) / r.height * height;  // pixels of the frame
        return { kind, button: Math.max(0, e.button), mods: mods(e), buttons: e.buttons, x, y, dx: 0, dy: 0, ...more };
      };
      // A move is sent once per frame of the screen, and before any other event.
      let move = null, last = null, request = 0;
      const sendMove = () => {
        cancelAnimationFrame(request);
        request = 0;
        if (!move) return;
        send(last ? { ...move, dx: move.x - last.x, dy: move.y - last.y } : move);
        last = move;
        move = null;
      };
      const on = (names, handler, options) => {
        for (const name of names) surface.addEventListener(name, (e) => { sendMove(); handler(e); }, options);
      };
      on(['pointerdown'], (e) => { surface.focus(); surface.setPointerCapture(e.pointerId); send(pointer(DOWN, e)); });
      on(['pointerup', 'pointercancel'], (e) => send(pointer(UP, e)));
      on(['pointerleave'], (e) => { if (!e.buttons) send(pointer(LEAVE, e)); });
      on(['wheel'], (e) => { e.preventDefault(); send(pointer(WHEEL, e, { dx: e.deltaX, dy: e.deltaY })); }, { passive: false });
      on(['keydown', 'keyup'], (e) => send({ kind: e.type === 'keydown' ? KEY_DOWN : KEY_UP, mods: mods(e), key: e.key }));
      surface.addEventListener('contextmenu', (e) => e.preventDefault());
      surface.addEventListener('pointermove', (e) => {
        move = pointer(MOVE, e);
        if (!request) request = requestAnimationFrame(sendMove);
      });
    }
  }
  if (!customElements.get('hydra-viewport')) customElements.define('hydra-viewport', HydraViewport);
})();
