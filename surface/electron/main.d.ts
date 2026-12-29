import type { EventEmitter } from 'node:events';
import type { BrowserWindow, WebContents } from 'electron';

export type HostState = 'idle' | 'starting' | 'running' | 'restarting' | 'failed' | 'stopped';

export interface Failure {
  reason: 'exited' | 'start-timeout' | 'no-frame' | 'spawn-error' | 'protocol-mismatch' | 'pipe-error';
  exitCode: number | null;
  signal: string | null;
  detail: string;
  /** Producers in a row that failed. */
  failures: number;
}

/** The limits of the producer's shutdown in milliseconds, 0 for none. */
export interface ShutdownLimits {
  answer?: number;
  renderer?: number;
  step?: number;
  exit?: number;
}

/** `DEFAULTS` in main.js explains the numbers. */
export interface SurfaceHostOptions {
  /** The window's. */
  webContents: WebContents;
  /** A program, which runs in its own folder. A name alone is looked for on the PATH. */
  producerPath: string;
  producerArgs?: readonly (string | number)[];
  /** The producer's environment, by default the app's. */
  env?: Record<string, string | undefined>;
  /** The `viewport-id` of the element, `main` by default. */
  id?: string;
  format?: 'bgra8' | 'rgba8' | 'rgba16f';
  colorSpace?: 'srgb' | 'linear' | 'p3';
  /** Frames that can be on their way, 2 to 16. */
  poolSize?: number;
  /** No shared textures. */
  forceCpu?: boolean;
  helloTimeoutMs?: number;
  firstFrameTimeoutMs?: number;
  slotTimeoutMs?: number;
  maxRestarts?: number;
  restartDelaysMs?: readonly number[];
  healthyMs?: number;
  shutdownLimitsMs?: ShutdownLimits;
  forceAfterMs?: number;
  /** Gets every line of the adapter and of the producer's output, by default on the console. */
  log?: (...text: unknown[]) => void;
}

export interface HostStatus {
  state: HostState;
  mode: 'texture' | 'cpu';
  /**
   * Why the frames are CPU frames, or empty. It starts with one of these, and some have a text after `: `.
   * - `no-textures`: this app or the producer cannot share pictures, or the producer stopped it.
   * - `adapter-mismatch`: Electron uses another graphics card than the producer, or another one than before.
   * - `import-error`: Electron did not take a picture, or a picture was not ready in time.
   * - `transfer-error`, `draw-error`: the page did not get a picture, or could not draw it.
   * - `slots-starved`: the page kept a picture for too long.
   */
  fallbackReason: string;
  failure: Failure | null;
  /** The producer's graphics card. */
  adapter: string | null;
}

/** Runs the producer of one `<hydra-viewport>` element. */
export class SurfaceHost extends EventEmitter<{ state: [HostState]; failed: [Failure]; fallback: [reason: string] }> {
  constructor(options: SurfaceHostOptions);
  readonly id: string;
  readonly state: HostState;
  readonly mode: 'texture' | 'cpu';
  readonly fallbackReason: string;
  status(): HostStatus;
  /** Ends the producer. The promise is for the time when it is gone. */
  stop(): Promise<void>;
  /** Starts the producer again, also after the host has given up. */
  restart(): void;
  /** Shared textures again after a change to CPU frames. */
  retryTexture(): void;
  /** For a window with `backgroundThrottling: false`. */
  watchWindow(window: BrowserWindow): void;
}
