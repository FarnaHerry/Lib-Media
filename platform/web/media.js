(() => {
  Module["createMediaPlayerBundle"] = () => {
    const P = Module.HuxerUI.PlatformPayload;
    const holder = {instance: null};

    class Player {
      constructor(events) {
        this.events = events;
        this.generation = 0n;
        this.seekId = 0n;
        this.video = null;
        this.reference = null;
        this.objectUrl = null;
        this.volume = 1;
        this.muted = false;
        this.rate = 1;
        this.buffering = false;
        this.ready = false;
        this.firstFrame = false;
        this.disposed = false;
        this.pendingStartPosition = 0;
        this.initialSeekPending = false;
        this.frameCallbackId = 0;
        this.onFrame = null;
      }

      error(code, message, fatal, platformCode = "") {
        if (this.disposed) return;
        this.events.emit("media", P.object({
          kind: P.string("error"), generation: P.int64(this.generation), seekId: P.int64(this.seekId),
          code: P.string(code), message: P.string("HuxerUI media: " + message),
          fatal: P.booleanValue(fatal), platformCode: P.string(platformCode),
        }));
      }

      send(kind) {
        const video = this.video;
        if (!video || this.disposed) return;
        const duration = Number.isFinite(video.duration) && video.duration >= 0 ? video.duration : null;
        const buffered = [];
        for (let i = 0; i < video.buffered.length; ++i) {
          buffered.push(P.list([P.doubleValue(video.buffered.start(i)), P.doubleValue(video.buffered.end(i))]));
        }
        this.events.emit("media", P.object({
          kind: P.string(kind), generation: P.int64(this.generation), seekId: P.int64(this.seekId),
          position: P.doubleValue(Number.isFinite(video.currentTime) ? Math.max(0, video.currentTime) : 0),
          duration: duration === null ? P.nullValue() : P.doubleValue(duration), buffered: P.list(buffered),
          seekable: this.ready && (video.seekable.length > 0 || video.readyState >= 3)
              ? P.booleanValue(duration !== null && video.seekable.length > 0)
              : P.nullValue(),
          audio: this.ready && video.audioTracks ? P.booleanValue(video.audioTracks.length > 0) : P.nullValue(),
          video: this.ready ? P.booleanValue(video.videoWidth > 0 && video.videoHeight > 0) : P.nullValue(),
          width: video.videoWidth > 0 ? P.doubleValue(video.videoWidth) : P.nullValue(),
          height: video.videoHeight > 0 ? P.doubleValue(video.videoHeight) : P.nullValue(),
          buffering: P.booleanValue(this.buffering),
        }));
      }

      stopFrameCallback() {
        if (this.video && this.frameCallbackId && typeof this.video.cancelVideoFrameCallback === "function") {
          this.video.cancelVideoFrameCallback(this.frameCallbackId);
        }
        this.frameCallbackId = 0;
      }

      publishVideoFrame() {
        const video = this.video;
        if (!video || this.disposed || video.videoWidth <= 0 || video.videoHeight <= 0) return;
        if (this.onFrame && typeof VideoFrame === "function") {
          try {
            const frame = new VideoFrame(video);
            this.onFrame(frame, video.videoWidth, video.videoHeight);
            frame.close();
          } catch (_) {}
        }
        if (!this.firstFrame) {
          this.firstFrame = true;
          this.send("firstFrame");
        }
      }

      scheduleFrameCallback() {
        const video = this.video;
        if (!video || this.disposed || typeof video.requestVideoFrameCallback !== "function") return;
        this.stopFrameCallback();
        const generation = this.generation;
        const onVideoFrame = () => {
          this.frameCallbackId = 0;
          if (this.disposed || this.video !== video || this.generation !== generation) return;
          this.publishVideoFrame();
          if (!video.paused && !video.ended) {
            this.frameCallbackId = video.requestVideoFrameCallback(onVideoFrame);
          }
        };
        this.frameCallbackId = video.requestVideoFrameCallback(onVideoFrame);
      }

      ensureVideo() {
        if (this.video) return this.video;
        const video = document.createElement("video");
        video.controls = false;
        video.playsInline = true;
        video.preload = "auto";
        video.crossOrigin = "anonymous";
        video.volume = this.volume;
        video.muted = this.muted;
        video.playbackRate = this.rate;
        this.video = video;
        return video;
      }

      clearSource() {
        this.ready = false;
        this.firstFrame = false;
        this.buffering = false;
        this.seekId = 0n;
        this.pendingStartPosition = 0;
        this.initialSeekPending = false;
        this.stopFrameCallback();
        if (this.listeners) this.listeners.abort();
        this.listeners = null;
        if (this.video) {
          this.video.pause();
          this.video.removeAttribute("src");
          this.video.load();
        }
        if (this.objectUrl) URL.revokeObjectURL(this.objectUrl);
        this.objectUrl = null;
        if (this.reference) this.reference.close();
        this.reference = null;
      }

      async prepare(args) {
        this.clearSource();
        this.generation = args.requireField("generation").requireInt64();
        const generation = this.generation;
        if (args.requireField("headers").fields().size) {
          this.error("unsupported", "Custom HTTP headers are unavailable for browser media elements", true);
          return;
        }
        const kind = args.requireField("kind").requireString();
        let source;
        if (kind === "file") {
          this.error("unsupported", "Use FileReference for browser files; virtual filesystem paths are not media URLs", true);
          return;
        }
        if (kind === "reference") {
          const reference = args.requireField("value").requireFileReference();
          this.reference = reference;
          try {
            const file = await reference.getFile();
            if (this.disposed || this.generation !== generation || this.reference !== reference) return;
            this.objectUrl = URL.createObjectURL(file);
            source = this.objectUrl;
          } catch (_) {
            if (!this.disposed && this.generation === generation && this.reference === reference) {
              this.error("permissionDenied", "The browser file could not be opened", true);
            }
            return;
          }
        } else {
          source = args.requireField("value").requireString();
        }

        const startPosition = args.requireField("startPosition").requireDouble();
        this.pendingStartPosition = startPosition > 0 ? startPosition : 0;

        const video = this.ensureVideo();
        video.volume = this.volume;
        video.muted = this.muted;
        video.playbackRate = this.rate;
        this.listeners = new AbortController();
        const listen = (name, callback) => video.addEventListener(name, () => {
          if (!this.disposed && this.video === video && this.generation === generation) callback();
        }, {signal: this.listeners.signal});

        listen("loadedmetadata", () => {
          if (this.pendingStartPosition > 0 && !this.initialSeekPending) {
            this.initialSeekPending = true;
            const target = Number.isFinite(video.duration) && video.duration >= 0
                ? Math.min(this.pendingStartPosition, video.duration)
                : this.pendingStartPosition;
            try {
              video.currentTime = target;
              return;
            } catch (_) {
              this.initialSeekPending = false;
              this.pendingStartPosition = 0;
            }
          }
          this.ready = true;
          this.send("ready");
          this.scheduleFrameCallback();
        });
        listen("loadeddata", () => {
          if (!this.initialSeekPending) this.publishVideoFrame();
        });
        listen("playing", () => {
          this.buffering = false;
          this.scheduleFrameCallback();
          this.send("playing");
        });
        listen("pause", () => {
          this.stopFrameCallback();
          if (!video.ended) this.send("paused");
        });
        listen("waiting", () => { this.buffering = true; this.send("update"); });
        listen("canplay", () => { this.buffering = false; this.send("update"); });
        listen("seeked", () => {
          if (this.initialSeekPending) {
            this.initialSeekPending = false;
            this.pendingStartPosition = 0;
            this.ready = true;
            this.send("ready");
            this.publishVideoFrame();
            this.scheduleFrameCallback();
            return;
          }
          this.publishVideoFrame();
          if (this.seekId) {
            this.send("seeked");
            this.seekId = 0n;
          }
        });
        listen("ended", () => { this.stopFrameCallback(); this.send("ended"); });
        listen("durationchange", () => { if (this.ready) this.send("update"); });
        listen("resize", () => { if (this.ready) this.send("update"); });
        listen("error", () => {
          const code = video.error ? video.error.code : 0;
          this.error(code === 2 ? "network" : code === 3 ? "decode" : code === 4 ? "unsupported" : "unknown",
            "The browser could not play the media source", true, String(code));
        });
        video.src = source;
        video.load();
      }

      playNow() {
        const video = this.video;
        const generation = this.generation;
        if (!video || this.disposed || this.initialSeekPending) return;
        video.playbackRate = this.rate;
        this.scheduleFrameCallback();
        video.play().catch(error => {
          if (this.disposed || this.video !== video || this.generation !== generation || error.name === "AbortError") return;
          this.error(error.name === "NotAllowedError" ? "playbackNotAllowed" : "output",
            "The browser rejected playback", false, error.name || "");
        });
      }

      pauseNow() {
        if (this.video) {
          this.stopFrameCallback();
          this.video.pause();
          this.send("paused");
        }
      }

      setFrameSink(sink) {
        this.onFrame = sink;
      }

      invoke(method, args, result) {
        if (this.disposed) {
          result.fail("media/disposed", "Media session is disposed", P.nullValue());
          return;
        }
        const ignoresGen = ["initialize", "prepare", "volume", "rate", "audioPolicy"].includes(method);
        if (!ignoresGen && args.requireField("generation").requireInt64() !== this.generation) {
          result.complete(P.nullValue());
          return;
        }
        switch (method) {
          case "initialize": break;
          case "prepare": {
            const generation = args.requireField("generation").requireInt64();
            this.prepare(args).catch(() => {
              if (!this.disposed && this.generation === generation) {
                this.error("invalidSource", "The media source could not be prepared", true);
              }
            });
            break;
          }
          case "clear": this.clearSource(); break;
          case "play": this.playNow(); break;
          case "pause": this.pauseNow(); break;
          case "volume":
            this.volume = args.requireField("volume").requireDouble();
            this.muted = args.requireField("muted").requireBoolean();
            if (this.video) {
              this.video.volume = this.volume;
              this.video.muted = this.muted;
            }
            break;
          case "rate":
            this.rate = args.requireField("rate").requireDouble();
            if (this.video) this.video.playbackRate = this.rate;
            break;
          case "audioPolicy": break;
          case "poll": if (this.ready) this.send("update"); break;
          case "seek":
            if (this.video) {
              this.seekId = args.requireField("seekId").requireInt64();
              try {
                const position = args.requireField("position").requireDouble();
                if (Math.abs(this.video.currentTime - position) < 1e-6) {
                  this.send("seeked");
                  this.seekId = 0n;
                } else {
                  this.video.currentTime = position;
                }
              } catch (_) {
                this.error("seekFailed", "The browser rejected the seek", false);
                this.seekId = 0n;
              }
            }
            break;
          default:
            result.fail("media/unknown-command", "Unknown media command", P.nullValue());
            return;
        }
        result.complete(P.nullValue());
      }

      dispose() {
        if (this.disposed) return;
        this.disposed = true;
        this.clearSource();
        if (this.video) {
          this.video.remove();
          this.video = null;
        }
        this.onFrame = null;
      }
    }

    return {holder, factory: {create(options, events) {
      options.requireNull();
      holder.instance = new Player(events);
      return holder.instance;
    }}};
  };
})();
