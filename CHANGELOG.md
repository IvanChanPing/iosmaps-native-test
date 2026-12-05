# Changelog

- 2026-12-05: 3D terrain (iOS-faithful): style-58 detailed ground is drawn with its own Z (whole ground mesh) and bridges/roadbed/sidewalk/lanes keep their source Z (15f9c7f); buildings and landmarks now sit at their own base elevation (s73 ring Z, absolute zMin+(zOffset+raw)*scale; verified same datum as the ground within 0.02 m on 4 Queensboro footprints; tiered tower sections start at the roof below within 0.09 m); trees placed on the terrain. Live key TESTAPP_TERRAIN (1 on, 0 old flat). MAP mode unchanged (byte comparison). Host-tested only; no device test yet.
- 2026-12-04: Tree/landmark ASTC atlases are uploaded once per distinct atlas and shared by the 3 LOD meshes (was up to 3 GPU copies); CPU copy freed after upload.
- 2026-12-04: Raised bridge and ramp roads in 3D: style-66 road tiles carry per-point heights (tag-20 tail, decoded per GeoServices decodeVerticesAfterPreamble); roads with attribute 14 == 2 (Apple isBridge) are drawn as raised strips in the building pass. Heights above the street they start from (ours, flat ground). Live keys TESTAPP_BRIDGES, TESTAPP_BRIDGE_WIDTH_M, TESTAPP_BRIDGE_DECK_M, TESTAPP_BRIDGE_RGB. Decoded-tile cache 15.
- 2026-12-04: gl diag line gains treeMaxMs (max ms per frame drawing trees+landmarks incl. first texture uploads) to catch the random tile wipe.
- 2026-12-04: Textures are now tinted by the material colour (tree textures are pure grey; landmarks without a colour use white).
- 2026-12-04: Textured iOS 3D landmarks and trees. tmesh.cpp now decodes the UV/normal attribute chunks (C++ output equals the GeoServices-verified reference for the Statue of Liberty and CN Tower, every integer); dvas.cpp dequantizes UVs; TreeAssets takes DvMt texture 0 (ASTC 8x8) of each material, stacks them into one atlas per mesh, and the tree shader samples it (28-byte vertices). Live key TESTAPP_TREE_TEXTURES (1 on, 0 off). Which DvMt texture iOS uses by night (texture 1) is not known.

- Adds iOS 3D tree rendering: per-tile instanced draws with 3 live-tunable LODs (TESTAPP_TREES, TESTAPP_TREE_LOD0_PX, TESTAPP_TREE_LOD1_PX) and auto-uploaded treeDiag diagnostics.

- Animate Map<->3D pitch with a tunable 500 ms ease-out tween and fill tiles with trees merged from finer style-58 child tiles

- Adds a Satellite mode button that draws Apple style-7 raster tiles with ancestor fallback, parallel fetchers, GPU/disk budgets and per-tile "sat" diagnostics. Not checked on a phone yet.
