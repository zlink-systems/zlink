# UDP prototype vendored versions

The yojimbo tree is the unmodified upstream `v1.15.2` tag at commit
`f0cde95f5a27ca345f83dad65dc36712366077db`.

| Component | Version | Evidence |
|---|---:|---|
| yojimbo | 1.15.2 | `include/yojimbo_config.h` |
| netcode | 1.4.9 | `netcode/netcode.h`; above the 1.4.5 token-reuse fix and the upstream manifest's 1.4.6 minimum |
| reliable | 1.4.5 | `reliable/reliable.h` |
| serialize | 2.1.3 | `serialize/serialize.h` |
| tlsf | bundled snapshot; no release version declared | no version identifier is declared in the vendored TLSF sources |
| sodium | bundled subset tracking libsodium 1.0.22 | `sodium/NOTES.md` |

The upstream `dependencies.manifest` pins serialize 2.1.3, reliable 1.4.5,
and netcode 1.4.9. No netcode replacement was needed: the checked-in copy is
newer than the required v1.4.5 token-reuse fix.
