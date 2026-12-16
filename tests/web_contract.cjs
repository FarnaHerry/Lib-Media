const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const sdk = process.argv[2] || process.env.HUXERUI_HOME;
if (!sdk) throw new Error("Pass the installed HuxerUI SDK directory");
const released = [];
const revoked = [];
global.Module = {huxeruiWebFileReferenceRelease: handle => released.push(handle)};
vm.runInThisContext(fs.readFileSync(path.join(sdk, "lib/cmake/HuxerUI/HuxerUIWebPlatformRegistry.js"), "utf8"));

class Video extends EventTarget {
  constructor() {
    super();
    this.style = {};
    this.currentTime = 0;
    this.duration = NaN;
    this.videoWidth = 1280;
    this.videoHeight = 720;
    this.readyState = 0;
    this.buffered = {length: 0};
    this.seekable = {length: 0};
    this.playbackRate = 1;
    this.paused = true;
    this.ended = false;
    this.plays = 0;
    this.pauses = 0;
    this.playError = null;
  }
  load() {}
  pause() { this.paused = true; ++this.pauses; }
  play() { this.paused = false; ++this.plays; return this.playError ? Promise.reject(this.playError) : Promise.resolve(); }
  remove() { this.parentElement = null; }
  removeAttribute(name) { delete this[name]; }
  fire(name) { this.dispatchEvent(new Event(name)); }
}
let createdVideos = 0;
global.document = {createElement: name => { assert.equal(name, "video"); ++createdVideos; return new Video(); }};
const revoke = URL.revokeObjectURL;
URL.revokeObjectURL = url => { revoked.push(url); revoke(url); };
vm.runInThisContext(fs.readFileSync(path.join(__dirname, "../platform/web/media.js"), "utf8"));
const P = Module.HuxerUI.PlatformPayload;
const events = [];
const bundle = Module.createMediaPlayerBundle();
const player = bundle.factory.create(P.nullValue(), {emit(name, payload) {
  assert.equal(name, "media");
  events.push(payload);
}});
function invoke(method, fields = {}) {
  let completed = false;
  player.invoke(method, P.object({generation: P.int64(player.generation), ...fields}), {
    complete(result) { result.requireNull(); completed = true; },
    fail(code, message) { throw new Error(`${code}: ${message}`); },
  });
  assert.equal(completed, true);
}
function prepare(generation, kind = "http", value = P.string("https://example.test/media.mp4"), headers = {}, startPosition = 0) {
  invoke("prepare", {
    generation: P.int64(generation),
    kind: P.string(kind),
    value,
    headers: P.object(headers),
    cacheKey: P.string(""),
    mimeType: P.string(""),
    startPosition: P.doubleValue(startPosition),
    useCache: P.booleanValue(true),
  });
}
const tick = () => new Promise(resolve => setImmediate(resolve));
const field = (name, payload = events.at(-1)) => payload.requireField(name);

(async () => {
  invoke("initialize", {
    identity: P.int64(1n),
    bufferProfile: P.string("fastStart"),
    audioPolicy: P.string("exclusiveWhenAudible"),
    cacheDir: P.nullValue(),
    cacheMaxBytes: P.nullValue(),
  });
  invoke("volume", {volume: P.doubleValue(0.4), muted: P.booleanValue(true)});
  invoke("rate", {rate: P.doubleValue(1.5)});
  prepare(1n);
  const video = player.video;
  assert.equal(createdVideos, 1);
  assert.equal(video.volume, 0.4);
  assert.equal(video.muted, true);
  assert.equal(video.playbackRate, 1.5);

  video.duration = 10;
  video.readyState = 1;
  video.fire("loadedmetadata");
  assert.equal(field("kind").requireString(), "ready");
  assert.equal(field("duration").requireDouble(), 10);
  assert.equal(field("seekable").isNull(), true);

  video.fire("loadeddata");
  assert.equal(field("kind").requireString(), "firstFrame");

  video.readyState = 4;
  video.seekable.length = 1;
  video.currentTime = 2;
  invoke("poll");
  assert.equal(field("position").requireDouble(), 2);
  assert.equal(field("seekable").requireBoolean(), true);

  player.playNow();
  assert.equal(video.plays, 1, "Play must reach the element before returning to preserve user activation");
  invoke("seek", {seekId: P.int64(3n), position: P.doubleValue(5), mode: P.string("fast")});
  video.fire("seeked");
  assert.equal(field("kind").requireString(), "seeked");
  assert.equal(field("seekId").requireInt64(), 3n);

  video.playError = {name: "NotAllowedError"};
  player.playNow();
  await tick();
  assert.equal(field("code").requireString(), "playbackNotAllowed");
  assert.equal(field("fatal").requireBoolean(), false);
  video.playError = null;

  // Prepare reuses the same <video> element and honors startPosition.
  prepare(2n, "http", P.string("https://example.test/ep2.mp4"), {}, 4.5);
  assert.equal(createdVideos, 1, "Prepare must reuse the underlying <video> element");
  assert.equal(player.video, video);
  video.duration = 20;
  video.fire("loadedmetadata");
  assert.equal(video.currentTime, 4.5);
  video.fire("seeked");
  assert.equal(events.some(e => e.requireField("generation").requireInt64() === 2n && e.requireField("kind").requireString() === "ready"), true);

  prepare(3n, "http", P.string("https://example.test/media.mp4"), {Authorization: P.string("test")});
  assert.equal(field("code").requireString(), "unsupported");

  prepare(4n, "file", P.string("file:///media.mp4"));
  assert.equal(field("code").requireString(), "unsupported");

  const bridge = Module.huxerUIWebPlatformBridge;
  const reference = bridge.createFileReference(1, 1, {file: new Blob(["test"])}, true);
  prepare(5n, "reference", P.fileReference(reference));
  await tick();
  const objectUrl = player.objectUrl;
  assert.ok(objectUrl.startsWith("blob:"));
  assert.equal(released.includes(1), false);
  invoke("clear");
  assert.ok(released.includes(1));
  assert.ok(revoked.includes(objectUrl));

  let resolveFile;
  const pending = bridge.createFileReference(2, 2, {handle: {getFile: () => new Promise(resolve => { resolveFile = resolve; })}}, true);
  prepare(6n, "reference", P.fileReference(pending));
  prepare(7n);
  resolveFile(new Blob(["old"]));
  await tick();
  assert.equal(player.generation, 7n, "Late FileReference resolution replaced the active source");
  assert.ok(released.includes(2));

  player.dispose();
  player.dispose();
  assert.equal(player.video, null);
  const finalCount = events.length;
  video.fire("ended");
  assert.equal(events.length, finalCount);
  assert.deepEqual(released, [1, 2]);
  console.log("Web v2 adapter contract tests passed (real SDK payloads, simulated media element)");
})().catch(error => { console.error(error); process.exitCode = 1; });
