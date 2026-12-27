# Cryptography Bill of Materials

docs/cbom.json is a Cryptography Bill of Materials (CBOM) for liboqs in CycloneDX 1.6 format. scripts/update_cbom.py generates it from the algorithm datasheets in docs/algorithms/kem and docs/algorithms/sig, and scripts/copy_from_upstream/copy_from_upstream.py runs it whenever an algorithm is imported or updated.

## SBOM and CBOM

A software bill of materials (SBOM) lists the software components a product is built from: packages, versions, licences. A CBOM lists the cryptography a product contains or uses: algorithms with their parameter sets, keys, certificates and protocols, and how they relate to each other and to the code that provides them. CycloneDX carries both in one document, so the liboqs CBOM records the algorithms liboqs provides and the libraries their implementations come from.

## What the CBOM records

- liboqs itself, as a library component.
- One cryptographic-asset component per algorithm parameter set, implementation and platform, with its primitive, functions, implementation platform and claimed NIST security level. The bom-ref has the form alg:PARAMETER-SET:IMPLEMENTATION:PLATFORM, for example alg:ML-KEM-768:ref:generic.
- The shared primitives liboqs supplies to those implementations (AES and SHA-3).
- One library component per upstream source of an algorithm, taken from the primary-upstream and optimized-upstreams entries of its datasheet: the upstream repository, the commit imported (as the component version and in its package URL where the upstream is on GitHub), its licence, and a note when liboqs applies copy_from_upstream patches. The bom-ref has the form upstream:ALGORITHM:UPSTREAM, for example upstream:ml_kem:primary-upstream.

Dependencies link these together. liboqs provides every algorithm implementation and depends on every upstream. Each implementation depends on the upstream it was imported from and on any shared primitive it uses.

## Regenerating and validating

    python3 scripts/update_cbom.py
    cd scripts && ./validate_cbom.sh

update_cbom.py rewrites docs/cbom.json only when something other than the liboqs version has changed. validate_cbom.sh checks the result against the CycloneDX 1.6 schema.
