# Test entry points

| Command | Scope | Requirements |
| --- | --- | --- |
| `make check` | Patch round trip, Rust unit tests, R0 feature links, R3 ABI and source checks | Local toolchain; Linux patch sources are restored afterward |
| `make check-r3-abi` | R3 ABI and source checks only | C compiler; Linux patch sources are restored afterward |
| `make test` | R0 boot and runtime smoke | Built R0 image and a compatible VM host |

`make check` is the default precommit gate. Run integration scripts named
`tests/test-oci-*.py` with their explicit image, rootfs, runtime and virtiofsd
arguments. They are separate from the local gate because each starts a guest.
The LTP runner and its current evidence live in the separate `artifact`
repository under `scripts/ltp/`.

`abi/` contains small native ABI probes. `apps/` contains guest fixtures and
their bundle inputs. `configs/` holds guest build variants. The top-level
`test-*.py` files include local checks and guest integration drivers;
`bench-*` files are measurement drivers. `r0/` records historical experiments
and result provenance. Its experiment patches are retained for reproducing
those measurements and are never part of the production Linux patch series.
