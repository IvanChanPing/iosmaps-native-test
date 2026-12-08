package com.iosmaps.renderer.demo

import android.app.ActivityManager
import android.app.Application
import android.content.Context
import android.os.Build
import org.acra.ReportField.ANDROID_VERSION
import org.acra.ReportField.APP_VERSION_CODE
import org.acra.ReportField.APP_VERSION_NAME
import org.acra.ReportField.PACKAGE_NAME
import org.acra.ReportField.PHONE_MODEL
import org.acra.ReportField.REPORT_ID
import org.acra.ReportField.STACK_TRACE
import org.acra.config.httpSender
import org.acra.data.StringFormat
import org.acra.ktx.initAcra
import org.acra.sender.HttpSender

/**
 * Purpose: capture uncaught Java failures in the Native Map test app and report previous process exits.
 * Invocation: Android creates this Application before MapActivity; ACRA starts in attachBaseContext.
 * Contract: ACRA persists minimal reports for automatic HTTPS retry. Report ID, package, app version
 * code/name, Android version, phone model and stack are included; logcat and preferences are excluded. Exception text remains
 * part of the stack and must be reviewed before any wider deployment.
 * The existing DiagLog transports bounded exit classifications and heap classes after startup on a
 * background thread. Android's exit history complements ACRA for native crashes and low-memory kills;
 * it does not supply their full stack. Repeated exit records remain possible until the system evicts them.
 * Verification: official ACRA/API contracts and source parsing; Android compile and real crash delivery pending.
 */
class RendererApp : Application() {
    override fun attachBaseContext(base: Context) {
        super.attachBaseContext(base)
        if (BuildConfig.DEBUG && BuildConfig.DIAGNOSTIC_URL.isNotEmpty()) initAcra {
            buildConfigClass = BuildConfig::class.java
            reportFormat = StringFormat.JSON
            reportContent = listOf(REPORT_ID, PACKAGE_NAME, APP_VERSION_CODE, APP_VERSION_NAME,
                ANDROID_VERSION, PHONE_MODEL, STACK_TRACE)
            sendReportsInDevMode = true
            httpSender {
                uri = BuildConfig.DIAGNOSTIC_URL.removeSuffix("/iosmaps-renderer-perf") + "/iosmaps-renderer-crash"
                httpMethod = HttpSender.Method.POST
                connectionTimeout = 5_000
                socketTimeout = 20_000
                dropReportsOnTimeout = false
            }
        }
    }

    /**
     * Purpose: reveal whether the phone offers a larger Java heap and why the prior test process ended.
     * Invocation: every process start. Contract: query on a daemon thread; log at most eight bounded
     * historical records to the already-existing box uploader, with no user data or blocking UI call.
     * Verification: API 30+ source contract; actual phone exit classification remains unverified.
     */
    override fun onCreate() {
        super.onCreate()
        DiagLog.init(this)
        // Purpose: normal Map launches also obtain cached/default renderer rules.
        // Invocation: common app startup. Contract: existing idempotent background
        // reader; first map never waits and later user selections outrank publications.
        // Verification: source/API checks; existing Flyover starter remains compatible.
        com.iosmaps.rea.flyover.FlyoverRules.refreshOnce(filesDir) { DiagLog.log(it) }
        Thread({
            try {
                val memory = getSystemService(ActivityManager::class.java)
                if (memory == null) {
                    DiagLog.log("exit history unavailable: ActivityManager missing")
                    return@Thread
                }
                DiagLog.log("heap class regularMiB=${memory.memoryClass} largeMiB=${memory.largeMemoryClass} " +
                    "activeMaxMiB=${Runtime.getRuntime().maxMemory() shr 20}")
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    memory.getHistoricalProcessExitReasons(packageName, 0, 8).forEach { info ->
                        DiagLog.log("exit previous reason=${info.reason} status=${info.status} " +
                            "timeMs=${info.timestamp} pssKiB=${info.pss} rssKiB=${info.rss}")
                    }
                }
            } catch (error: Exception) {
                DiagLog.log("exit history FAILED ${error.javaClass.simpleName}")
            }
        }, "renderer-exit-history").apply { isDaemon = true }.start()
    }
}
