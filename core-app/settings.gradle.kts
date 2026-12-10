// iOS Maps Core: the fresh C++ + Compose map app (2026-12-10). Toolchain copied from Safari26, which builds green on CI.
pluginManagement { repositories { google(); mavenCentral(); gradlePluginPortal() } }
dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories { google(); mavenCentral() }
}
rootProject.name = "IosMapsCore"
include(":app")
