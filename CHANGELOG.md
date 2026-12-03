# Changelog

## 2026-12-03 20:10 UTC — Master label appearance switch gate

- Source commit 991a26f40ec55c4667f3a597967c8cf3d7138f64 changes only MapRoadLabels.java: all six wanted/draw profile/text selections use one captured Scene.appleColors value. OFF retains constructor Paint profiles, prior uppercase place casing and distinct legacy raster identities; ON uses source profiles. Existing engine, worker, atlas, projection, occlusion and fades retained.
- Validation: memory-only JDK JavacTask.parse reported zero syntax errors; exact one-file remote diff readback passed. No Android analysis, code generation or build performed. Draft PR: https://github.com/IvanChanPing/iosmaps-native-test/pull/4 .
- UNDONE: combined road/label/building/POI/Flyover appearance integration; missing visible choices; native-repository Android build/type checks; actual ON/OFF/relaunch and reference-scene UI checks; main merge.
