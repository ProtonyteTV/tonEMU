import Flutter
import CoreVideo
import OpenGLES

/// The picture the core draws, shown by Flutter's `Texture(textureId:)` widget.
final class FrameTexture: NSObject, FlutterTexture {
    var textureId: Int64 = 0
    weak var registry: FlutterTextureRegistry?

    private let lock = NSLock()
    private var latest: CVPixelBuffer?
    private var pool: CVPixelBufferPool?
    private var poolW = 0, poolH = 0

    /// OpenGL ES cores finish their picture on the GPU. A CPU read of that buffer right after glFlush can see a black or
    /// half-drawn frame, so a snapshot asks the emulation thread for one glFinish and waits (briefly) for it.
    private var gpuFrames = false                 // set by GLBridge on its first present
    private var finishRequested = false
    private var finishDone: DispatchSemaphore?
    private var frameSeq = 0                      // counts shown pictures (software, OpenGL ES and Vulkan)

    /// Flutter's raster thread asks for the newest frame.
    func copyPixelBuffer() -> Unmanaged<CVPixelBuffer>? {
        lock.lock(); defer { lock.unlock() }
        guard let b = latest else { return nil }
        return Unmanaged.passRetained(b)
    }

    /// Emulation thread: a fresh BGRA buffer of this size (IOSurface backed, usable by Metal and OpenGL ES).
    func makeBuffer(width: Int, height: Int) -> CVPixelBuffer? {
        if pool == nil || width != poolW || height != poolH {
            let attrs: [CFString: Any] = [
                kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_32BGRA,
                kCVPixelBufferWidthKey: width,
                kCVPixelBufferHeightKey: height,
                kCVPixelBufferIOSurfacePropertiesKey: [:] as [String: Any],
                kCVPixelBufferMetalCompatibilityKey: true,
                kCVPixelBufferOpenGLESCompatibilityKey: true,
            ]
            var p: CVPixelBufferPool?
            CVPixelBufferPoolCreate(nil, nil, attrs as CFDictionary, &p)
            pool = p; poolW = width; poolH = height
        }
        guard let pool = pool else { return nil }
        var pb: CVPixelBuffer?
        guard CVPixelBufferPoolCreatePixelBuffer(nil, pool, &pb) == kCVReturnSuccess else { return nil }
        return pb
    }

    /// The newest frame as an independent image (software AND GPU cores). Reading the pixel buffer the
    /// texture already shows means screenshots and save-state thumbnails also work for OpenGL ES cores,
    /// whose frames never exist on the CPU otherwise.
    func snapshotImage() -> CGImage? {
        // GL core: let the next frame be finished on the GPU first (max 250 ms; a paused game keeps the last frame).
        lock.lock()
        let gl = gpuFrames
        var sem: DispatchSemaphore?
        if gl && !finishRequested {
            sem = DispatchSemaphore(value: 0)
            finishDone = sem; finishRequested = true
        }
        lock.unlock()
        if let sem = sem, sem.wait(timeout: .now() + 0.25) == .timedOut {
            lock.lock(); finishRequested = false; finishDone = nil; lock.unlock()
        }
        // No picture shown yet (a Vulkan core publishes nothing until its first finished frame): wait for one.
        guard var b = waitForLatest(seconds: 0.3) else { return nil }
        var (img, blank) = FrameTexture.copy(b)
        if blank {
            // An all-black picture is what a Vulkan readback gives right after start, a resize or a skipped frame.
            // Give the core a few frames to draw something real; a genuinely black game screen is kept as it is.
            lock.lock(); let seq0 = frameSeq; lock.unlock()
            let deadline = Date().addingTimeInterval(0.3)
            while blank && Date() < deadline {
                usleep(25_000)
                lock.lock(); let seq = frameSeq; let cur = latest; lock.unlock()
                if seq != seq0, let c = cur {
                    b = c
                    (img, blank) = FrameTexture.copy(b)
                    if !blank { break }
                }
            }
        }
        return img
    }

    private func waitForLatest(seconds: Double) -> CVPixelBuffer? {
        let deadline = Date().addingTimeInterval(seconds)
        while true {
            lock.lock(); let buf = latest; lock.unlock()
            if let b = buf { return b }
            if Date() >= deadline { return nil }
            usleep(20_000)
        }
    }

    /// Copies a pixel buffer into its own CGImage and reports whether the sampled pixels are all black.
    private static func copy(_ b: CVPixelBuffer) -> (CGImage?, Bool) {
        CVPixelBufferLockBaseAddress(b, .readOnly)
        defer { CVPixelBufferUnlockBaseAddress(b, .readOnly) }
        guard let base = CVPixelBufferGetBaseAddress(b) else { return (nil, false) }
        let w = CVPixelBufferGetWidth(b), h = CVPixelBufferGetHeight(b), pitch = CVPixelBufferGetBytesPerRow(b)
        guard w > 0, h > 0 else { return (nil, false) }
        let bytes = base.assumingMemoryBound(to: UInt8.self)
        var blank = true
        outer: for gy in 0..<16 {
            let row = bytes + min(h - 1, gy * h / 16) * pitch
            for gx in 0..<16 {
                let px = row + min(w - 1, gx * w / 16) * 4
                if px[0] != 0 || px[1] != 0 || px[2] != 0 { blank = false; break outer }
            }
        }
        return (FrameTexture.makeImage(pixels: UnsafeRawPointer(base), width: w, height: h, bytesPerRow: pitch), blank)
    }

    /// BGRA pixels -> a CGImage that owns its own copy (the source memory may be reused right after).
    /// The alpha byte is ignored: a GPU core's render target can have alpha 0.
    static func makeImage(pixels: UnsafeRawPointer, width: Int, height: Int, bytesPerRow: Int) -> CGImage? {
        let cs = CGColorSpaceCreateDeviceRGB()
        let info = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.noneSkipFirst.rawValue
        guard let src = CGContext(data: UnsafeMutableRawPointer(mutating: pixels), width: width, height: height,
                                  bitsPerComponent: 8, bytesPerRow: bytesPerRow, space: cs, bitmapInfo: info),
              let view = src.makeImage(),
              let dst = CGContext(data: nil, width: width, height: height, bitsPerComponent: 8,
                                  bytesPerRow: 0, space: cs, bitmapInfo: info) else { return nil }
        dst.draw(view, in: CGRect(x: 0, y: 0, width: width, height: height))
        return dst.makeImage()
    }

    // MARK: direct frame sink (Vulkan cores): the core's picture is written straight into the pixel buffer

    private var pending: CVPixelBuffer?

    /// Emulation thread: a locked pixel buffer to write BGRA rows into, and its row pitch in bytes.
    fileprivate func sinkAcquire(width: Int, height: Int, pitch: UnsafeMutablePointer<Int>) -> UnsafeMutablePointer<UInt32>? {
        guard let buf = makeBuffer(width: width, height: height) else { return nil }
        CVPixelBufferLockBaseAddress(buf, [])
        guard let base = CVPixelBufferGetBaseAddress(buf) else {
            CVPixelBufferUnlockBaseAddress(buf, [])
            return nil
        }
        pending = buf
        pitch.pointee = CVPixelBufferGetBytesPerRow(buf)
        return base.assumingMemoryBound(to: UInt32.self)
    }

    fileprivate func sinkPublish() {
        guard let buf = pending else { return }
        pending = nil
        CVPixelBufferUnlockBaseAddress(buf, [])
        present(buf)
    }

    fileprivate func sinkDiscard() {
        guard let buf = pending else { return }
        pending = nil
        CVPixelBufferUnlockBaseAddress(buf, [])
    }

    /// A duplicate frame: show the newest buffer again.
    fileprivate func sinkRepeat() {
        registry?.textureFrameAvailable(textureId)
    }

    /// The table the C host calls for GPU (Vulkan) frames. `self` must stay alive until lh_destroy returns.
    func makeSink() -> LHFrameSink {
        var s = LHFrameSink()
        s.ctx = Unmanaged.passUnretained(self).toOpaque()
        s.acquire = { p, w, h, pitch in
            guard let p = p, let pitch = pitch else { return nil }
            return Unmanaged<FrameTexture>.fromOpaque(p).takeUnretainedValue()
                .sinkAcquire(width: Int(w), height: Int(h), pitch: pitch)
        }
        s.publish = { p, _, _ in if let p = p { Unmanaged<FrameTexture>.fromOpaque(p).takeUnretainedValue().sinkPublish() } }
        s.discard = { p in if let p = p { Unmanaged<FrameTexture>.fromOpaque(p).takeUnretainedValue().sinkDiscard() } }
        s.again = { p in if let p = p { Unmanaged<FrameTexture>.fromOpaque(p).takeUnretainedValue().sinkRepeat() } }
        return s
    }

    /// GLBridge, emulation thread, before it blits: true when a snapshot is waiting for a glFinish.
    fileprivate func markGpuFrames() { lock.lock(); gpuFrames = true; lock.unlock() }
    fileprivate func finishWanted() -> Bool { lock.lock(); defer { lock.unlock() }; return finishRequested }
    /// GLBridge, after glFinish and present: wakes the waiting snapshot.
    fileprivate func finishDoneSignal() {
        lock.lock(); let s = finishDone; finishDone = nil; finishRequested = false; lock.unlock()
        s?.signal()
    }

    /// Shows a finished buffer (software or GPU).
    func present(_ buf: CVPixelBuffer) {
        lock.lock(); latest = buf; frameSeq += 1; lock.unlock()
        registry?.textureFrameAvailable(textureId)
    }

    /// Emulation thread: copies a BGRA frame (alpha already 255) into a pixel buffer and shows it.
    func push(_ src: UnsafePointer<UInt32>, width: Int, height: Int) {
        guard let buf = makeBuffer(width: width, height: height) else { return }

        CVPixelBufferLockBaseAddress(buf, [])
        if let dst = CVPixelBufferGetBaseAddress(buf) {
            let dstPitch = CVPixelBufferGetBytesPerRow(buf)
            let rowBytes = width * 4
            let raw = UnsafeRawPointer(src)
            for y in 0..<height {
                memcpy(dst + y * dstPitch, raw + y * rowBytes, rowBytes)
            }
        }
        CVPixelBufferUnlockBaseAddress(buf, [])

        present(buf)
    }
}

// MARK: - OpenGL ES bridge for hardware-rendered cores

/// Gives a libretro core an OpenGL ES 3 context and a framebuffer to draw into. Each finished frame is
/// blitted (and flipped if the core draws bottom-up) into an IOSurface-backed pixel buffer, which Flutter
/// shows as a texture. No CPU copy.
final class GLBridge {
    private weak var texture: FrameTexture?
    private var ctx: EAGLContext?
    private var cache: CVOpenGLESTextureCache?
    private var outFbo: GLuint = 0
    private var coreFbo: GLuint = 0, coreTex: GLuint = 0, coreDepth: GLuint = 0

    init(texture: FrameTexture) { self.texture = texture }

    static func from(_ p: UnsafeMutableRawPointer) -> GLBridge {
        Unmanaged<GLBridge>.fromOpaque(p).takeUnretainedValue()
    }

    /// The table the C host calls. `self` must stay alive until lh_destroy returns.
    func hooks() -> LHGLHooks {
        var h = LHGLHooks()
        h.ctx = Unmanaged.passUnretained(self).toOpaque()
        h.create = { p in p.map { GLBridge.from($0).create() ? 1 : 0 } ?? 0 }
        h.make_current = { p, on in if let p = p { GLBridge.from(p).makeCurrent(on != 0) } }
        h.alloc = { p, w, hh, depth, stencil in
            guard let p = p else { return 0 }
            return GLBridge.from(p).alloc(width: GLsizei(w), height: GLsizei(hh), depth: depth != 0, stencil: stencil != 0)
        }
        h.present = { p, w, hh, flip in
            if let p = p { GLBridge.from(p).present(width: Int(w), height: Int(hh), flip: flip != 0) }
        }
        h.destroy = { p in if let p = p { GLBridge.from(p).destroy() } }
        return h
    }

    fileprivate func create() -> Bool {
        guard let c = EAGLContext(api: .openGLES3) else { return false }
        ctx = c
        EAGLContext.setCurrent(c)
        guard CVOpenGLESTextureCacheCreate(kCFAllocatorDefault, nil, c, nil, &cache) == kCVReturnSuccess else {
            EAGLContext.setCurrent(nil); ctx = nil; return false
        }
        glGenFramebuffers(1, &outFbo)
        return true
    }

    fileprivate func makeCurrent(_ on: Bool) {
        EAGLContext.setCurrent(on ? ctx : nil)
    }

    private func freeTarget() {
        if coreFbo != 0 { glDeleteFramebuffers(1, &coreFbo); coreFbo = 0 }
        if coreTex != 0 { glDeleteTextures(1, &coreTex); coreTex = 0 }
        if coreDepth != 0 { glDeleteRenderbuffers(1, &coreDepth); coreDepth = 0 }
    }

    /// The core's render target: a colour texture plus an optional depth/stencil buffer. Returns its FBO.
    fileprivate func alloc(width: GLsizei, height: GLsizei, depth: Bool, stencil: Bool) -> UInt32 {
        freeTarget()
        glGenTextures(1, &coreTex)
        glBindTexture(GLenum(GL_TEXTURE_2D), coreTex)
        glTexImage2D(GLenum(GL_TEXTURE_2D), 0, GL_RGBA8, width, height, 0, GLenum(GL_RGBA), GLenum(GL_UNSIGNED_BYTE), nil)
        glTexParameteri(GLenum(GL_TEXTURE_2D), GLenum(GL_TEXTURE_MIN_FILTER), GL_NEAREST)
        glTexParameteri(GLenum(GL_TEXTURE_2D), GLenum(GL_TEXTURE_MAG_FILTER), GL_NEAREST)
        glTexParameteri(GLenum(GL_TEXTURE_2D), GLenum(GL_TEXTURE_WRAP_S), GL_CLAMP_TO_EDGE)
        glTexParameteri(GLenum(GL_TEXTURE_2D), GLenum(GL_TEXTURE_WRAP_T), GL_CLAMP_TO_EDGE)

        glGenFramebuffers(1, &coreFbo)
        glBindFramebuffer(GLenum(GL_FRAMEBUFFER), coreFbo)
        glFramebufferTexture2D(GLenum(GL_FRAMEBUFFER), GLenum(GL_COLOR_ATTACHMENT0), GLenum(GL_TEXTURE_2D), coreTex, 0)
        if depth || stencil {
            glGenRenderbuffers(1, &coreDepth)
            glBindRenderbuffer(GLenum(GL_RENDERBUFFER), coreDepth)
            glRenderbufferStorage(GLenum(GL_RENDERBUFFER), GLenum(GL_DEPTH24_STENCIL8), width, height)
            glFramebufferRenderbuffer(GLenum(GL_FRAMEBUFFER), GLenum(GL_DEPTH_STENCIL_ATTACHMENT),
                                      GLenum(GL_RENDERBUFFER), coreDepth)
        }
        if glCheckFramebufferStatus(GLenum(GL_FRAMEBUFFER)) != GLenum(GL_FRAMEBUFFER_COMPLETE) {
            freeTarget()
            return 0
        }
        return coreFbo
    }

    /// Called from inside retro_run, with the context current.
    fileprivate func present(width: Int, height: Int, flip: Bool) {
        guard let tex = texture, let cache = cache, coreFbo != 0,
              let buf = tex.makeBuffer(width: width, height: height) else { return }
        var cvTex: CVOpenGLESTexture?
        let r = CVOpenGLESTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, cache, buf, nil, GLenum(GL_TEXTURE_2D), GL_RGBA,
            GLsizei(width), GLsizei(height), GLenum(0x80E1) /* GL_BGRA_EXT */, GLenum(GL_UNSIGNED_BYTE), 0, &cvTex)
        guard r == kCVReturnSuccess, let t = cvTex else { return }
        let target = CVOpenGLESTextureGetTarget(t), name = CVOpenGLESTextureGetName(t)

        glBindTexture(target, name)
        glTexParameteri(target, GLenum(GL_TEXTURE_WRAP_S), GL_CLAMP_TO_EDGE)
        glTexParameteri(target, GLenum(GL_TEXTURE_WRAP_T), GL_CLAMP_TO_EDGE)
        glBindFramebuffer(GLenum(GL_DRAW_FRAMEBUFFER), outFbo)
        glFramebufferTexture2D(GLenum(GL_DRAW_FRAMEBUFFER), GLenum(GL_COLOR_ATTACHMENT0), target, name, 0)
        glBindFramebuffer(GLenum(GL_READ_FRAMEBUFFER), coreFbo)
        let w = GLint(width), h = GLint(height)
        // GL's row 0 is the bottom of the picture, a pixel buffer's row 0 is the top: flip while copying.
        glBlitFramebuffer(0, 0, w, h, 0, flip ? h : 0, w, flip ? 0 : h,
                          GLbitfield(GL_COLOR_BUFFER_BIT), GLenum(GL_NEAREST))
        glBindFramebuffer(GLenum(GL_FRAMEBUFFER), coreFbo)   // leave the core's target bound, as it expects
        tex.markGpuFrames()
        let wantFinish = tex.finishWanted()
        if wantFinish { glFinish() } else { glFlush() }       // glFinish only when a snapshot / thumbnail is waiting
        tex.present(buf)
        if wantFinish { tex.finishDoneSignal() }
        CVOpenGLESTextureCacheFlush(cache, 0)
    }

    fileprivate func destroy() {
        if ctx != nil {
            EAGLContext.setCurrent(ctx)
            freeTarget()
            if outFbo != 0 { glDeleteFramebuffers(1, &outFbo); outFbo = 0 }
            cache = nil
            EAGLContext.setCurrent(nil)
        }
        ctx = nil
    }
}