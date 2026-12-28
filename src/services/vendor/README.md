# Retired Schema bridge sources

These locally patched headers are retained for historical comparison only.
They are neither built nor installed. See ../schema.c for the C17 implementation.

The hashes below identify the upstream archives. The original licenses are retained.
No build-time network is needed.

The former implementation used the exception-enabled Valijson bridge. Its parser does not use standard
streams. Only the aborting fallback in exceptions.hpp includes iostream for cerr.
picojson includes istream and ostream for its stream overloads. This avoids
initializing global cin/cout for every CLI invocation. Valijson empty arrays and objects and the
picojson stream error string use function-local statics. Their storage lives for
the process lifetime, and unused containers need no pre-main allocation.
The ARMv7 null storage
initialization fix is retained. Recheck these changes on dependency updates.

- Valijson v1.1.3: https://github.com/tristanpenman/valijson/tree/v1.1.3
  BSD-2-Clause. Archive SHA-256:
  `887b53b1a924f6fe0b35fa3bbc9bbbe5ae8c72097b7f0f7c17b45f4cfa646029`
  Download: https://codeload.github.com/tristanpenman/valijson/tar.gz/refs/tags/v1.1.3
- picojson v1.3.0: https://github.com/kazuho/picojson/tree/v1.3.0
  BSD-2-Clause. Archive SHA-256:
  `056805ca2691798f5545935a14bb477f2e1d827c9fb862e6e449dbea22801c7d`
  Download: https://codeload.github.com/kazuho/picojson/tar.gz/refs/tags/v1.3.0
  Build uses PICOJSON_USE_INT64 as required by Valijson's adapter.

The current `schema-normalize.c` uses yyjson 0.12.0 for cloning,
serialization and numeric parsing. The strict engine is `pg_schema_check`
in `schema.c`. TypeBox 1.3.27 is only an opt-in source-test dependency.
