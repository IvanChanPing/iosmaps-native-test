// Purpose: pin AGP's built-in Kotlin compiler without resolving the legacy Android plugin marker.
// Invocation: native demo Gradle builds, including the public GitHub APK workflow.
// Contract: retain Kotlin 2.4.0; AGP applies Kotlin support to the app module itself.
// Verification: use Android's documented KGP classpath declaration; CI compiles the actual app.
buildscript {
    repositories { google(); mavenCentral() }
    dependencies { classpath("org.jetbrains.kotlin:kotlin-gradle-plugin:2.4.0") }
}

plugins {
    id("com.android.application") version "9.2.0" apply false
}
