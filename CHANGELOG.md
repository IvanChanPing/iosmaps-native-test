# Changelog

- 2026-12-04: gl diag line gains treeMaxMs (max ms per frame drawing trees+landmarks incl. first texture uploads) to catch the random tile wipe.
- 2026-12-04: Textures are now tinted by the material colour (tree textures are pure grey; landmarks without a colour use white).
- 2026-12-04: Textured iOS 3D landmarks and trees. tmesh.cpp now decodes the UV/normal attribute chunks (C++ output equals the GeoServices-verified reference for the Statue of Liberty and CN Tower, every integer); dvas.cpp dequantizes UVs; TreeAssets takes DvMt texture 0 (ASTC 8x8) of each material, stacks them into one atlas per mesh, and the tree shader samples it (28-byte vertices). Live key TESTAPP_TREE_TEXTURES (1 on, 0 off). Which DvMt texture iOS uses by night (texture 1) is not known.

- Adds iOS 3D tree rendering: per-tile instanced draws with 3 live-tunable LODs (TESTAPP_TREES, TESTAPP_TREE_LOD0_PX, TESTAPP_TREE_LOD1_PX) and auto-uploaded treeDiag diagnostics.

- Animate Map<->3D pitch with a tunable 500 ms ease-out tween and fill tiles with trees merged from finer style-58 child tiles
