# Conditional road appearance widths

2026-12-03 20:02 UTC — Runtime consolidation: the existing IPC3 palette now contains PID94/97/404/105 width overrides with all prior color/label fields unchanged. The old IWA1 sidecar is preserved at docs/evidence/ios_road_widths.iwa1 for audit and is no longer packaged or loaded. The original IWA1 format below describes that retained evidence. Existing engines and the persisted appearance switch remain unchanged.

2026-12-03 19:32 UTC — Original stylesheet-derived visual data for the existing renderer. No engine replacement. This first data commit does not activate the asset; the companion worker-side reader follows on this branch.

## IWA1 format

Little endian: magic IWA1; uint32 style count, conditional count, reference count; 32-byte IRS2 SHA-256; uint32 starts[style count+1]; uint16 conditional references[reference count]. Each condition stores uint8 clause count, then uint32 attribute key + uint8 value count + uint16 values for each clause. Each of 24 zoom rows contains uint8 presence mask, float32 PID94, float32 PID97, float32 PID404, uint8 PID105. Mask bits 1/2/4/8 indicate presence in that order. Absent values do not override prior values; explicit zero does. Apply matching conditions in reference order. Every clause must match its original feature attribute.

11572 style slots, 170 conditionals, 60502 references, 227830 bytes. Asset SHA-256 d8099e584b539aca4035b502c4c3aa56d8b448c88ae7d8b21a8be304f05ece30. IRS2 SHA-256 910519421fe00f2999f08d40d260dc10f6d4536d9a8918149197cb0532598430.

Validation: exact binary roundtrip for every field and reference. Four unchanged VMP4 fixtures supplied 372 road and 255 polygon features, 69 distinct attribute sets; 63 matched, six unmatched. All 6048 comparisons against the existing source resolver agreed. This validates data, not Java integration or screen appearance. Existing compiler conditional-identity assumptions and in-range easing limitations remain documented research boundaries. Preserve IPC2/ILV1 and existing engines; bounded immutable loading belongs on tile workers, never the GL thread.
