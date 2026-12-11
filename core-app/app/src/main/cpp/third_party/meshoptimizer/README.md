# meshoptimizer indexing subset

Upstream: https://github.com/zeux/meshoptimizer/tree/9e1f07b159d3cb777f1c67ed31fc11fd117986f4

Version 1.3, MIT license. These four files are byte-identical to that revision:

- `meshoptimizer.h` — SHA-256 `e3688ef553f603391747895a5c221ef1528574cc7f8173782417a96cb531f61b`
- `indexgenerator.cpp` — SHA-256 `f362cdcd8af10016333bf699347a9364335987f413f061e5b7e8cafe3b498948`
- `allocator.cpp` — SHA-256 `d2cc48691fe2f4c6d097bf7a766389cfb7f83ca14a5f747e3944332656d02254`
- `LICENSE.md` — SHA-256 `f03037ca7bad1e3eb7f4a63fa6084a8baabd5ba30d3c239a9a7f35705d873e26`

`buildDetailMesh` uses vertex remapping once to share binary-identical packed vertices. It keeps triangle order,
material ranges, and the existing UInt16 partitioner. No simplification, position filtering, runtime download,
or camera-dependent geometry work is enabled. Both Android and the Actions host checks link this same subset.
