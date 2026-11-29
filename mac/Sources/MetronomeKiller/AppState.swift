import Combine
import SwiftUI

/**
 * Which page is showing, and one place that knows what "play" means right now.
 * The keyboard, the menu bar and the media keys all come through here, so they
 * always do the same thing.
 */
@MainActor
final class AppState: ObservableObject {
    @Published var section: ContentView.Section = .metronome

    // Set once at launch (see App.swift). LEARN: "weak" because the app owns
    // these objects; AppState only points at them.
    weak var metronome: Metronome?
    weak var practice: Practice?

    private var watch: [AnyCancellable] = []

    func connect(_ m: Metronome, _ p: Practice) {
        metronome = m; practice = p
        watch = [
            // Media keys and Control Center show the metronome while it plays.
            m.$playing.removeDuplicates().sink { [weak m] playing in
                Task { @MainActor in
                    guard let m else { return }
                    NowPlaying.metronome(bpm: m.settings.bpm, playing: playing)
                }
            },
        ]
    }

    var isPlaying: Bool { metronome?.playing ?? false }

    /** Space or the play/pause key: a practice tool on Practice, else the metronome. */
    func togglePlay() {
        if section == .practice, let practice { practice.toggle(); return }
        metronome?.togglePlay()
    }
}
