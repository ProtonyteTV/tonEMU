import AVFoundation

/// Plays the core's audio. The C host owns the sample ring and the resampling; this only gives it
/// an output to render into.
final class AudioOut {
    private let engine = AVAudioEngine()
    private var node: AVAudioSourceNode?
    private var interruptionObserver: NSObjectProtocol?
    private var configObserver: NSObjectProtocol?
    private let maxFrames = 8192
    private var scratch: UnsafeMutablePointer<Float>

    init() { scratch = UnsafeMutablePointer<Float>.allocate(capacity: 8192 * 2) }
    deinit { scratch.deallocate() }

    /// How the game's sound shares the phone with everything else. The default is the old behaviour.
    enum SessionMode: String {
        /// Plays even with the silent switch on, and stops other apps' music while a game runs.
        case playback
        /// Like playback (ignores the silent switch) but other apps' music keeps playing underneath.
        case mix
        /// Follows the silent switch and mixes with other apps' music.
        case ambient

        init(name: String?) { self = SessionMode(rawValue: name ?? "") ?? .playback }
    }

    /// Audio-session calls fail for real reasons (a phone call, another app holding the session). Say so in the log.
    private static func attempt(_ what: String, _ body: () throws -> Void) {
        do { try body() } catch { fputs("[tonEMU] audio: \(what) failed: \(error)\n", stderr) }
    }

    func start(host: OpaquePointer, mode: SessionMode = .playback) {
        let session = AVAudioSession.sharedInstance()
        switch mode {
        case .playback: AudioOut.attempt("setCategory(playback)") { try session.setCategory(.playback, mode: .default, options: []) }
        case .mix:      AudioOut.attempt("setCategory(playback+mix)") { try session.setCategory(.playback, mode: .default, options: [.mixWithOthers]) }
        case .ambient:  AudioOut.attempt("setCategory(ambient)") { try session.setCategory(.ambient, mode: .default, options: []) }
        }
        AudioOut.attempt("setPreferredIOBufferDuration") { try session.setPreferredIOBufferDuration(0.01) }
        AudioOut.attempt("setActive") { try session.setActive(true) }

        let rate = engine.outputNode.outputFormat(forBus: 0).sampleRate
        let outRate = rate > 0 ? rate : 48000
        let format = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: outRate, channels: 2, interleaved: false)!

        let source = AVAudioSourceNode(format: format) { [weak self] _, _, frameCount, abl -> OSStatus in
            guard let self = self else { return noErr }
            let list = UnsafeMutableAudioBufferListPointer(abl)
            let n = min(Int(frameCount), self.maxFrames)
            lh_audio_render(host, self.scratch, Int32(n), outRate)
            if list.count >= 2,
               let lp = list[0].mData, let rp = list[1].mData {
                let l = lp.assumingMemoryBound(to: Float.self)
                let r = rp.assumingMemoryBound(to: Float.self)
                for i in 0..<n { l[i] = self.scratch[i * 2]; r[i] = self.scratch[i * 2 + 1] }
                if n < Int(frameCount) {            // oversized request: silence, not garbage
                    for i in n..<Int(frameCount) { l[i] = 0; r[i] = 0 }
                }
            }
            return noErr
        }
        node = source
        engine.attach(source)
        engine.connect(source, to: engine.mainMixerNode, format: format)
        AudioOut.attempt("engine.start") { try engine.start() }

        interruptionObserver = NotificationCenter.default.addObserver(
            forName: AVAudioSession.interruptionNotification, object: nil, queue: .main
        ) { [weak self] note in
            guard let self = self,
                  let raw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
                  AVAudioSession.InterruptionType(rawValue: raw) == .ended else { return }
            self.resume()
        }
        // Plugging in / removing headphones or Bluetooth changes the output device; the engine stops itself
        // and stays silent until it is started again.
        configObserver = NotificationCenter.default.addObserver(
            forName: .AVAudioEngineConfigurationChange, object: engine, queue: .main
        ) { [weak self] _ in self?.resume() }
    }

    /// Brings the sound back after anything that can silence it (a call, Siri, an alarm, a route change,
    /// coming back from the background). The "interruption ended" notification does not always arrive.
    func resume() {
        AudioOut.attempt("resume setActive") { try AVAudioSession.sharedInstance().setActive(true) }
        if !engine.isRunning { AudioOut.attempt("resume engine.start") { try engine.start() } }
    }

    func stop() {
        if let o = interruptionObserver { NotificationCenter.default.removeObserver(o) }
        if let o = configObserver { NotificationCenter.default.removeObserver(o) }
        interruptionObserver = nil; configObserver = nil
        engine.stop()
        if let n = node { engine.detach(n) }
        node = nil
        // Let other apps' music come back once the game is closed (the session used to stay active).
        AudioOut.attempt("setActive(false)") { try AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation) }
    }
}
