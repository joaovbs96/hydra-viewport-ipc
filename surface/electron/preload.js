'use strict';
// The Electron adapter's part for the preload script. It draws the frames of main.js into the element's canvas and gives the page
// `window.hydraViewport`, for hydra-viewport.js. One file, because a sandboxed preload script cannot load another.
const { contextBridge, ipcRenderer, sharedTexture } = require('electron');

const CHANNEL = 'hydra-viewport';  // of all messages to and from main.js
const CONTEXT_RESTORE_MS = 1500;  // for a lost WebGL context to come back

const VERTEX_SHADER = `#version 300 es
out vec2 uv;
void main() {
  uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}`;
// uv.y is 0 at the bottom of the canvas, and at the first row of the texture. The canvas takes colours that are multiplied with
// their alpha, as those of most frames are. The curve of sRGB is for those that are not.
const FRAGMENT_SHADER = `#version 300 es
precision highp float;
uniform sampler2D tex;
uniform bool bottomUp, bgra, linear, straight, keepAlpha;
in vec2 uv;
out vec4 color;
void main() {
  vec4 c = texture(tex, bottomUp ? uv : vec2(uv.x, 1.0 - uv.y));
  if (bgra) c = c.bgra;
  if (straight) c.rgb *= c.a;
  if (!keepAlpha) c.a = 1.0;
  if (linear && c.a > 0.0) {
    vec3 v = c.rgb / c.a;
    vec3 bright = 1.055 * pow(max(v, 0.0), vec3(1.0 / 2.4)) - 0.055;
    c.rgb = c.a * mix(12.92 * v, bright, greaterThan(v, vec3(0.0031308)));
  }
  color = c;
}`;
const toSrgb = (v) => (v > 0.0031308 ? 1.055 * v ** (1 / 2.4) - 0.055 : 12.92 * v);

// Draws frames into a canvas. A frame is the producer's message (w, h, bottomUp, cs, alpha and, with rows, fmt).
class Painter {
  constructor(canvas) {
    this.canvas = canvas;
    this.gl = canvas.getContext('webgl2', { antialias: false, depth: false, powerPreference: 'high-performance' });
    if (this.gl) this.prepare(); else this.context = canvas.getContext('2d');
  }

  isLost() { return Boolean(this.gl && this.gl.isContextLost()); }

  // The driver that draws, in ANGLE's words. Empty when it is not known.
  driver() {
    const names = this.gl && this.gl.getExtension('WEBGL_debug_renderer_info');
    return (names && this.gl.getParameter(names.UNMASKED_RENDERER_WEBGL)) || '';
  }

  // Also for a context that has come back: it has lost everything.
  prepare() {
    if (this.isLost()) return;
    const { gl } = this;
    const program = gl.createProgram();
    for (const [type, source] of [[gl.VERTEX_SHADER, VERTEX_SHADER], [gl.FRAGMENT_SHADER, FRAGMENT_SHADER]]) {
      const shader = gl.createShader(type);
      gl.shaderSource(shader, source);
      gl.compileShader(shader);
      gl.attachShader(program, shader);
    }
    gl.linkProgram(program);
    if (!gl.getProgramParameter(program, gl.LINK_STATUS)) throw new Error(`the shaders do not link: ${gl.getProgramInfoLog(program)}`);
    gl.useProgram(program);
    gl.bindVertexArray(gl.createVertexArray());
    this.uniforms = {};
    for (const name of ['bottomUp', 'bgra', 'linear', 'straight', 'keepAlpha']) this.uniforms[name] = gl.getUniformLocation(program, name);
    this.videoTexture = this.createTexture();
    this.rowsTexture = null;
    this.rowsKey = '';
  }

  createTexture() {
    const { gl } = this;
    const texture = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, texture);
    for (const name of [gl.TEXTURE_MIN_FILTER, gl.TEXTURE_MAG_FILTER]) gl.texParameteri(gl.TEXTURE_2D, name, gl.NEAREST);
    for (const name of [gl.TEXTURE_WRAP_S, gl.TEXTURE_WRAP_T]) gl.texParameteri(gl.TEXTURE_2D, name, gl.CLAMP_TO_EDGE);
    return texture;
  }

  // videoFrame, or the bytes of the rows.
  draw(frame, videoFrame, rows, keepAlpha) {
    const { canvas, gl } = this;
    if (!gl && videoFrame) throw new Error('WebGL is not available');
    if (canvas.width !== frame.w || canvas.height !== frame.h) { canvas.width = frame.w; canvas.height = frame.h; }
    const colorSpace = frame.cs === 'p3' ? 'display-p3' : 'srgb';
    if (!gl) { this.drawWithoutWebGL(frame, rows, keepAlpha, colorSpace); return; }
    if (gl.drawingBufferColorSpace !== colorSpace) gl.drawingBufferColorSpace = gl.unpackColorSpace = colorSpace;
    if (videoFrame) {
      gl.bindTexture(gl.TEXTURE_2D, this.videoTexture);
      // Chromium takes a video frame's colours as multiplied with their alpha, and divides them by it without this.
      gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, videoFrame);  // converts to the colour space above
      gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
    } else {
      this.upload(frame, rows);
    }
    gl.uniform1i(this.uniforms.bottomUp, frame.bottomUp);
    gl.uniform1i(this.uniforms.bgra, !videoFrame && frame.fmt === 'bgra8');
    gl.uniform1i(this.uniforms.linear, !videoFrame && frame.cs === 'linear');
    gl.uniform1i(this.uniforms.straight, frame.alpha === 'straight');
    gl.uniform1i(this.uniforms.keepAlpha, keepAlpha);
    gl.viewport(0, 0, gl.drawingBufferWidth, gl.drawingBufferHeight);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
  }

  upload(frame, rows) {
    const { gl } = this;
    const half = frame.fmt === 'rgba16f';
    const key = `${frame.w}x${frame.h} ${half}`;
    if (this.rowsKey !== key) {
      gl.deleteTexture(this.rowsTexture);
      this.rowsTexture = this.createTexture();
      gl.texStorage2D(gl.TEXTURE_2D, 1, half ? gl.RGBA16F : gl.RGBA8, frame.w, frame.h);
      this.rowsKey = key;
    }
    gl.bindTexture(gl.TEXTURE_2D, this.rowsTexture);
    const [type, data] = half ? [gl.HALF_FLOAT, halfFloats(rows, Uint16Array)] : [gl.UNSIGNED_BYTE, rows];
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, frame.w, frame.h, gl.RGBA, type, data);
  }

  // The last resort, as on a computer without a graphics card.
  drawWithoutWebGL(frame, rows, keepAlpha, colorSpace) {
    const { w, h } = frame;
    const half = frame.fmt === 'rgba16f';
    const from = half ? halfFloats(rows, Float16Array) : rows;
    const scale = half ? 1 : 1 / 255;
    const [red, blue] = frame.fmt === 'bgra8' ? [2, 0] : [0, 2];
    const encode = frame.cs === 'linear' ? toSrgb : (v) => v;
    const image = new ImageData(w, h, { colorSpace });
    const to = image.data;
    for (let y = 0, i = 0; y < h; y++) {
      let at = 4 * w * (frame.bottomUp ? h - 1 - y : y);
      for (let x = 0; x < w; x++, i += 4, at += 4) {
        const own = Math.min(1, from[at + 3] * scale);
        const alpha = keepAlpha ? own : 1;
        // This canvas takes colours that are not multiplied with their alpha.
        const k = (frame.alpha === 'straight' ? own : 1) * scale / (alpha || 1);
        to[i] = 255 * encode(from[at + red] * k);
        to[i + 1] = 255 * encode(from[at + 1] * k);
        to[i + 2] = 255 * encode(from[at + blue] * k);
        to[i + 3] = 255 * alpha;
      }
    }
    this.context.putImageData(image, 0, 0);
  }
}

// The rows of a frame can start at any byte, but the elements of an array of half floats only at an even one.
function halfFloats(rows, Type) {
  const even = rows.byteOffset % 2 ? rows.slice() : rows;
  return new Type(even.buffer, even.byteOffset, even.byteLength / 2);
}

const viewports = new Map();  // by number
let count = 0;

// One element of the page, from its registration to detach().
class Viewport {
  constructor({ id, canvas, view, visible, alpha, onFrame, onStatus, onApp }) {
    // Unique also after a reload: main.js takes only messages with the number that was attached last.
    this.number = `${performance.timeOrigin}-${++count}`;
    this.id = id;
    this.view = view;
    this.visible = visible;
    this.alpha = alpha;
    this.hooks = { onFrame, onStatus, onApp };
    this.pool = 0;          // the number of the textures
    this.textures = [];
    this.next = null;       // the newest frame, not drawn yet: { frame, pool, rows, videoFrame }
    this.drawn = null;      // the last one, while its texture is in use
    this.request = 0;       // of an animation frame
    this.setCanvas(canvas);
  }

  send(name, ...args) { ipcRenderer.send(CHANNEL, this.number, name, ...args); }

  attach() { this.send('attach', this.id, this.view, this.visible, this.painter.driver()); }

  detach() {
    viewports.delete(this.number);
    cancelAnimationFrame(this.request);
    clearTimeout(this.restoreTimer);
    this.setTextures(0, []);
    this.send('detach');
  }

  setView(view) {
    this.view = view;
    this.send('view', view);
  }

  setVisible(visible) {
    if (visible === this.visible) return;
    this.visible = visible;
    if (!visible) this.dropFrames();
    this.send('visible', visible);
  }

  // ------------------------------------------------------------------ the canvas
  setCanvas(canvas) {
    this.canvas = canvas;
    this.painter = new Painter(canvas);
    this.contextLost = false;
    if (this.painter.isLost()) this.onContextLost();
    canvas.addEventListener('webglcontextlost', (event) => {
      event.preventDefault();  // otherwise it is not restored
      if (canvas === this.canvas) this.onContextLost();
    });
    canvas.addEventListener('webglcontextrestored', () => {
      if (canvas !== this.canvas) return;
      clearTimeout(this.restoreTimer);
      this.painter.prepare();
      this.contextLost = false;
      this.send('driver', this.painter.driver());  // the GPU process may have another one now
      this.send('refresh');
    });
  }

  // A context that does not come back needs a new canvas. Without WebGL that gets a 2D context.
  onContextLost() {
    this.contextLost = true;
    this.dropFrames();
    clearTimeout(this.restoreTimer);
    this.restoreTimer = setTimeout(() => {
      const canvas = document.createElement('canvas');
      this.canvas.replaceWith(canvas);
      this.setCanvas(canvas);
      if (!this.contextLost) this.send('driver', this.painter.driver());
      this.send('refresh');
    }, CONTEXT_RESTORE_MS);
  }

  // ------------------------------------------------------------------ frames
  // A producer has other textures after a change of the size. None: it has gone, or sends rows.
  setTextures(pool, transfers) {
    this.dropFrames();
    for (const texture of this.textures.splice(0)) { try { texture.release(); } catch { /* the GPU process is gone */ } }
    if (this.pool) this.send('pool-free', this.pool);
    this.pool = pool;
    try {
      for (const transfer of transfers) this.textures.push(sharedTexture.subtle.finishTransferSharedTexture(transfer));
    } catch (e) {
      this.send('fallback', `transfer-error: ${e}`);
    }
  }

  onFrame(frame, pool, rows) {
    const next = { frame, pool, rows, videoFrame: null };
    if (!this.visible || this.contextLost || (!rows && pool !== this.pool)) { this.giveBack(next); return; }
    if (this.next) this.giveBack(this.next);
    this.next = next;
    this.requestDraw();
  }

  requestDraw() {
    if (!this.request) this.request = requestAnimationFrame(() => { this.request = 0; this.draw(); });
  }

  draw() {
    if (this.drawn) this.giveBack(this.drawn);
    this.drawn = null;
    const { next } = this;
    this.next = null;
    if (!next) return;
    const { frame, rows } = next;
    try {
      if (!rows) next.videoFrame = this.textures[frame.slot].getVideoFrame();
      this.painter.draw(frame, next.videoFrame, rows, this.alpha);
    } catch (e) {
      this.giveBack(next);
      if (rows) console.error('hydra-viewport:', e); else this.send('fallback', `draw-error: ${e}`);
      return;
    }
    if (rows) {
      this.giveBack(next);
    } else {
      this.drawn = next;  // Chromium copies the texture after this call: it goes back with the next refresh of the screen
      this.requestDraw();
    }
    this.send('drawn');
    this.hooks.onFrame?.({ frame: frame.seq, width: frame.w, height: frame.h, metadata: frame.meta, mode: rows ? 'cpu' : 'texture' });
  }

  giveBack({ frame, pool, rows, videoFrame }) {
    if (videoFrame) videoFrame.close();
    if (rows) this.send('cpu-frame-taken'); else this.send('slot-free', pool, frame.slot);
  }

  dropFrames() {
    for (const frame of [this.next, this.drawn]) if (frame) this.giveBack(frame);
    this.next = this.drawn = null;
  }
}

// ------------------------------------------------------------------ messages of main.js
const FROM_MAIN = {
  pool: (viewport, pool, transfers) => viewport.setTextures(pool, transfers),
  frame: (viewport, frame, pool) => viewport.onFrame(frame, pool, null),
  'cpu-frame': (viewport, frame, rows) => viewport.onFrame(frame, 0, rows),
  status: (viewport, status) => viewport.hooks.onStatus?.(status),
  app: (viewport, bytes) => viewport.hooks.onApp?.(bytes),
};

ipcRenderer.on(CHANNEL, (_event, number, name, ...args) => {
  // A host that was made after its element.
  if (name === 'host') { for (const viewport of viewports.values()) if (viewport.id === args[0]) viewport.attach(); return; }
  const viewport = viewports.get(number);
  if (viewport) FROM_MAIN[name](viewport, ...args);
});

window.addEventListener('pagehide', () => { for (const viewport of [...viewports.values()]) viewport.detach(); });

contextBridge.exposeInMainWorld('hydraViewport', {
  // options: id, canvas, view { width, height, dpr }, visible, alpha and the functions onFrame, onStatus and onApp.
  register(options) {
    const viewport = new Viewport(options);
    viewports.set(viewport.number, viewport);
    viewport.attach();
    return {
      setView: (view) => viewport.setView(view),
      setVisible: (visible) => viewport.setVisible(visible),
      setAlpha: (alpha) => { viewport.alpha = alpha; },
      input: (event) => viewport.send('input', event),
      sendApp: (bytes) => viewport.send('app', bytes),
      detach: () => viewport.detach(),
    };
  },
});
