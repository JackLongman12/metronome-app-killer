package com.metronomekiller.app.update

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageInstaller
import android.net.Uri
import android.os.Build
import android.provider.Settings
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File

/**
 * LEARN — how an app can update itself:
 * 1. Android only lets apps install APKs if the user allowed "Install unknown
 *    apps" for that app (checked by [canInstall]).
 * 2. The new APK must be signed with the SAME key as the installed one, or
 *    Android refuses. That's why CI signs every build with one secret key.
 * 3. The new APK's versionCode must be higher (CI uses the run number).
 * PackageInstaller "sessions" are the modern API: open a session, stream the
 * APK bytes into it, commit, and Android reports back through a broadcast.
 */
object UpdateInstaller {

    fun canInstall(context: Context): Boolean =
        context.packageManager.canRequestPackageInstalls()

    /**
     * True when Android will install our update with no "Do you want to update?"
     * prompt: Android 12+, install permission given, and this app installed the
     * current version itself (it's the "installer of record"). The very first
     * update after installing from a browser or file manager still asks once.
     */
    fun canUpdateSilently(context: Context): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S || !canInstall(context)) return false
        return runCatching {
            context.packageManager.getInstallSourceInfo(context.packageName).installingPackageName == context.packageName
        }.getOrDefault(false)
    }

    /** Opens the "Install unknown apps" toggle for this app. */
    fun openInstallPermissionSettings(context: Context) {
        context.startActivity(
            Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:${context.packageName}"))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
    }

    /**
     * Installs [apk] over the current app via a PackageInstaller session.
     * On Android 12+ this is silent once this app is the "installer of record"
     * (i.e. after the first self-update); otherwise Android shows a confirm dialog.
     * The result is delivered to [InstallResultReceiver].
     */
    suspend fun install(context: Context, apk: File) = withContext(Dispatchers.IO) {
        val installer = context.packageManager.packageInstaller
        val params = PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL).apply {
            setAppPackageName(context.packageName)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_NOT_REQUIRED)
            }
            // Android 14+: claim "update ownership", so later updates keep coming
            // from us silently (another store would have to ask you first).
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) setRequestUpdateOwnership(true)
        }
        val sessionId = installer.createSession(params)
        installer.openSession(sessionId).use { session ->
            session.openWrite("base.apk", 0, apk.length()).use { out ->
                apk.inputStream().use { it.copyTo(out) }
                session.fsync(out)
            }
            val flags = PendingIntent.FLAG_UPDATE_CURRENT or
                (if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) PendingIntent.FLAG_MUTABLE else 0)
            val pending = PendingIntent.getBroadcast(
                context, sessionId, Intent(context, InstallResultReceiver::class.java), flags
            )
            session.commit(pending.intentSender)
        }
    }
}
