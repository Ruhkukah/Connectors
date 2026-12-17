# MoexConnector 1.0.0

This repository builds three independent C++20 paths for MOEX.

| Path | Executables | Scope |
| --- | --- | --- |
| FAST | `moex_fast_md_runner`, `moex_asts_md_runner` | Read-only SPECTRA and ASTS feeds |
| Full Order Log | `moexctl`, `moex_full_order_log_dtc_runner`, `fol_flat_reader` | CGate order log, trading and private reconciliation |
| TWIME | `moex_twime_cert_runner` | Standalone SPECTRA TEST sessions and order scripts. See the [operator runbook](docs/twime_operator_runbook.md). |

## CGate certification scope

The original CGate build supports own-account trading through MOEX PLAZA II. The declared commands are AddOrder, DelOrder, DelUserOrders and MoveOrder. Certification instructions, questionnaire answers and the operator manual are in [CERTIFICATION.md](CERTIFICATION.md).

The original AGGR20 runtime target is the official CGate 6.102.0 distributive shipped with Spectra 9.9 on Linux. Supply the vendor runtime, configuration and negotiated schemes locally. Credentials remain outside the repository. The default tests load the fake CGate runtime and use no exchange connection.

The first certificate covers private replication, reference/session state, AGGR20 market data and the declared command path. Public FORTS_DEALS_REPL remains opt-in and disabled by default. FullOrderLog, TWIME, C ABI V1–V3, .NET integration and DTC order entry are outside this scope. The earlier integration is archived at `archive/pre-cgate-certification-remediation-20260930`.

The read-only DTC server publishes market data for consumers such as Kairos. Trading uses the native CGate command path and configured account/instrument limits.

## Build and test

Install Zstd development headers and PyYAML in the Python environment used by CMake. The TWIME tests use offline fixtures and local loopback connections. FAST template checks use the local template cache when available. Building from main does not reproduce an already certified binary.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

`BUILD_TESTING=OFF` omits the fake runtime and test targets. `MOEX_BUILD_APPS=OFF` builds the libraries without operator applications. The `moexctl` startup record identifies product version 1.0.0, `source_git_sha` and the executable SHA-256; the DTC receipt also includes the source revision when the checkout provides one.

Useful focused checks:

```sh
ctest --test-dir build -L plaza2 --output-on-failure
ctest --test-dir build -L dtc --output-on-failure
ctest --test-dir build -L sanitizer --output-on-failure
```

Use `moex_connector_host_dtc_runner --help` and `moexctl --help` for operator arguments. Vendor installation helpers remain under `scripts/vps/`.

License: MIT. See [LICENSE](LICENSE). See [SECURITY.md](SECURITY.md) for the credential and private-data policy.

### Signal shutdown during private reconnect

The trading CLI keeps its bounded ten-second signal drain. When private history
is incomplete and no working order is known for an instrument, it defers that
shutdown cancellation until the current TRADE and USERORDERBOOK reconstruction
is complete. A fresh proven-empty scope uses the existing strict no-op; known
working orders still enter the normal cancellation path immediately. Reconnect
never converts a rejected or uncertain cancellation into an acknowledgement.
Incomplete reconstruction, pending acknowledgements, or working orders produce
an incomplete drain and exit 8, including on a second signal. A later link loss
invalidates the reconstruction proof. This source change does not qualify or
retroactively change any previously executed native run.
