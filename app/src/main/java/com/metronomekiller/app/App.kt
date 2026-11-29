package com.metronomekiller.app

import android.app.Application
import com.metronomekiller.app.engine.MetronomeController

/**
 * The Application object: created once, before any screen, and lives as long as
 * the app process does.
 *
 * LEARN: this is a simple form of "dependency injection" — one place builds the
 * long-lived objects, and everything else gets them from here via `App.from(context)`.
 * It's registered in AndroidManifest.xml with android:name=".App".
 */
class App : Application() {
    lateinit var prefs: AppPrefs
        private set
    lateinit var metronome: MetronomeController
        private set
    lateinit var practice: com.metronomekiller.app.practice.PracticeController
        private set

    override fun onCreate() {
        super.onCreate()
        CrashLog.install(this)
        prefs = AppPrefs(this)
        // Recorded click sounds must reach the engine before its audio stream first opens.
        com.metronomekiller.app.engine.SampleLoader.load(this)
        metronome = MetronomeController(this, prefs)
        SongsRemoval.run(this)
        practice = com.metronomekiller.app.practice.PracticeController(this, metronome)
        // Setlists were removed (build 32): delete the saved file. LEARN: delete() just
        // returns false if it's already gone, so this is safe to run every launch.
        java.io.File(filesDir, "setlists.json").delete()
    }

    companion object {
        fun from(context: android.content.Context) = context.applicationContext as App
    }
}
