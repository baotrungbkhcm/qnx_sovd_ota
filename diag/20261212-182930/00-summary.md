# Diagnostic report 20261212-182930

- Commit: `435ec8f Improve source code`
- Host: `Linux 6.8.0-139-generic x86_64`, QNX_HOST: `/home/trung/qnx800/host/linux/x86_64`
- Target: `192.168.52.129` (x86_64), failed steps: **0**

| # | Step | Result | Time | Log |
|---|---|---|---|---|
| 01 | env | PASS | 0s | [01-env.log](01-env.log) |
| 02 | host-build | PASS | 2s | [02-host-build.log](02-host-build.log) |
| 03 | host-tests | PASS | 14s | [03-host-tests.log](03-host-tests.log) |
| 04 | qnx-configure | PASS | 0s | [04-qnx-configure.log](04-qnx-configure.log) |
| 05 | qnx-build | PASS | 5s | [05-qnx-build.log](05-qnx-build.log) |
| 06 | target-reachable | PASS | 0s | [06-target-reachable.log](06-target-reachable.log) |
| 07 | deploy | PASS | 4s | [07-deploy.log](07-deploy.log) |
| 08 | target-start | PASS | 11s | [08-target-start.log](08-target-start.log) |
| 09 | smoke-test | PASS | 18s | [09-smoke-test.log](09-smoke-test.log) |
| 10 | offer-packages | PASS | 3s | [10-offer-packages.log](10-offer-packages.log) |
| 11 | scenarios | PASS | 48s | [11-scenarios.log](11-scenarios.log) |
| 12 | self-healing | PASS | 9s | [12-self-healing.log](12-self-healing.log) |
| 13 | target-state | PASS | 0s | [13-target-state.log](13-target-state.log) |
| 14 | sovd-state | PASS | 1s | [14-sovd-state.log](14-sovd-state.log) |
| 15 | slog2 | PASS | 0s | [15-slog2.log](15-slog2.log) |
| 16 | audit | PASS | 0s | [16-audit.log](16-audit.log) |

## QNX configuration
```
-- Check for working C compiler: /home/trung/qnx800/host/linux/x86_64/usr/bin/qcc - skipped
-- HAM supervision disabled (libham not found or OTA_USE_HAM=OFF)
-- secpol spawn types enabled (/home/trung/qnx800/target/qnx/x86_64/lib/libsecpol.so)
```
## QNX build: 0 error(s), 0 warning(s)
```
```
## 09-smoke-test
```
=== 1. read all apps
=== 1b. text command: drive at 50 km/h
=== 2. interlock: Park while moving must be rejected
=== 3. zero-disconnect hot swap of bms to the other slot and back (proxy level, ota-core state untouched)
=== 4. OTA through the SOVD gateway: see README (dashboard or curl)
SMOKE TEST PASSED
```
## 11-scenarios
```
PASS  discovery: 4 apps
PASS  demo packages offered
PASS  adas: answering on slot A, version 1.0.0
PASS  bms: answering on slot A, version 1.0.0
PASS  hvac: answering on slot A, version 1.0.0
PASS  vcu: answering on slot A, version 1.0.0
PASS  driving: bms-1.1.0 rejected (OTA-0010)
PASS  driving: hvac-1.1.0 committed
PASS  vehicle parked
PASS  parked: bms-1.1.0 committed
PASS  bms runs 1.1.0 after commit
PASS  bms state handed over (SoC continues)
PASS  adas-1.1.0-segv: rolled back with OTA-0020
PASS  adas-1.1.0-segv: adas still on its previous version
PASS  adas-1.1.0-segv: rollback time measured
PASS  adas-1.1.0-hang: rolled back with OTA-0021
PASS  adas-1.1.0-hang: adas still on its previous version
PASS  adas-1.1.0-hang: rollback time measured
PASS  adas-1.1.0-latency: rolled back with OTA-0022
PASS  adas-1.1.0-latency: adas still on its previous version
PASS  adas-1.1.0-latency: rollback time measured
PASS  adas-1.1.0-leak: rolled back with OTA-0022
PASS  adas-1.1.0-leak: adas still on its previous version
PASS  adas-1.1.0-leak: rollback time measured
PASS  adas-1.1.0-malicious: rolled back with SEC-0001
PASS  adas-1.1.0-malicious: adas still on its previous version
PASS  adas-1.1.0-malicious: rollback time measured
PASS  vcu unaffected by the adas updates
PASS  bms unaffected by the adas updates
PASS  hvac unaffected by the adas updates
PASS  adas faults stored
PASS  tampered package rejected (OTA-0002)
PASS  downgrade rejected (OTA-0003)
PASS  audit trail records requests with client identity
34/34 checks passed
```
## 12-self-healing
```
```
## slog2: warnings and errors (last 60)
```
Dec 12 15:14:43.226               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D4:F0) - Over ecam boundry addr=23b829e000, dclb_addr23b82a5fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.226               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D5:F0) - Over ecam boundry addr=23b82a6000, dclb_addr23b82adfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.226               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D6:F0) - Over ecam boundry addr=23b82ae000, dclb_addr23b82b5fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.226               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D7:F0) - Over ecam boundry addr=23b82b6000, dclb_addr23b82bdfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.226               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D8:F0) - Over ecam boundry addr=23b82be000, dclb_addr23b82c5fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.226               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D9:F0) - Over ecam boundry addr=23b82c6000, dclb_addr23b82cdfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.226               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D10:F0) - Over ecam boundry addr=23b82ce000, dclb_addr23b82d5fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.226               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D11:F0) - Over ecam boundry addr=23b82d6000, dclb_addr23b82ddfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D12:F0) - Over ecam boundry addr=23b82de000, dclb_addr23b82e5fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D13:F0) - Over ecam boundry addr=23b82e6000, dclb_addr23b82edfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D14:F0) - Over ecam boundry addr=23b82ee000, dclb_addr23b82f5fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D15:F0) - Over ecam boundry addr=23b82f6000, dclb_addr23b82fdfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D16:F0) - Over ecam boundry addr=23b82fe000, dclb_addr23b8305fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D17:F0) - Over ecam boundry addr=23b8306000, dclb_addr23b830dfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D18:F0) - Over ecam boundry addr=23b830e000, dclb_addr23b8315fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D19:F0) - Over ecam boundry addr=23b8316000, dclb_addr23b831dfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D20:F0) - Over ecam boundry addr=23b831e000, dclb_addr23b8325fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D21:F0) - Over ecam boundry addr=23b8326000, dclb_addr23b832dfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D22:F0) - Over ecam boundry addr=23b832e000, dclb_addr23b8335fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D23:F0) - Over ecam boundry addr=23b8336000, dclb_addr23b833dfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D24:F0) - Over ecam boundry addr=23b833e000, dclb_addr23b8345fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D25:F0) - Over ecam boundry addr=23b8346000, dclb_addr23b834dfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D26:F0) - Over ecam boundry addr=23b834e000, dclb_addr23b8355fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D27:F0) - Over ecam boundry addr=23b8356000, dclb_addr23b835dfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D28:F0) - Over ecam boundry addr=23b835e000, dclb_addr23b8365fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D29:F0) - Over ecam boundry addr=23b8366000, dclb_addr23b836dfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D30:F0) - Over ecam boundry addr=23b836e000, dclb_addr23b8375fff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  ERROR,0,0,0 [28676:1]: do_ecam_quick_mapping(B255:D31:F0) - Over ecam boundry addr=23b8376000, dclb_addr23b837dfff, ecam_end_addr=23b037e000
Dec 12 15:14:43.227               pci_server.28676              pci_log      0  INFO ,1,-10,0 [28676:1]: + PCI Server v3.1 init complete, OK [(PCI_ERR_OK)] +
Dec 12 15:14:43.280                devb_eide.90123                 slog      0  PCI WARN [90123]: _pci_attach() - deprecated interface. Switch your code to the new PCI server API's in <pci/pci.h>
Dec 12 15:14:43.280                devb_eide.90123                 slog      0  PCI WARN [90123]: _pci_present() - deprecated interface. Switch your code to the new PCI server API's in <pci/pci.h>
Dec 12 15:14:43.281                devb_eide.90123                 slog      0  PCI WARN [90123]: _pci_read_config_bus() - deprecated interface. Switch your code to the new PCI server API's in <pci/pci.h>
Dec 12 15:14:43.283                devb_eide.90123                 slog      0  PCI WARN [90123]: _pci_attach_device() - deprecated interface. Switch your code to the new PCI server API's in <pci/pci.h>
Dec 12 15:14:43.312                devb_eide.90123                 slog      0  eide_identify_devices: probing dev 0 status 50, error 0
Dec 12 15:14:43.312                devb_eide.90123                 slog      0  eide_identify_devices: probing dev 1 status 0, error 0
Dec 12 15:14:43.413                devb_eide.90123                 slog      0  PCI WARN [90123]: _pci_write_config_bus() - deprecated interface. Switch your code to the new PCI server API's in <pci/pci.h>
Dec 12 15:14:43.414                devb_eide.90123                 slog      0  eide_identify_devices: probing dev 0 status 7f, error 7f
Dec 12 15:14:43.414                devb_eide.90123                 slog      0  eide_identify_devices: probing dev 1 status 7f, error 7f
Dec 12 15:14:43.415                devb_eide.90123                 slog      0  PCI WARN [90123]: _pci_detach_device() - deprecated interface. Switch your code to the new PCI server API's in <pci/pci.h>
Dec 12 15:14:45.050                 io_sock.188432          main_buffer     20  vmx0: Using MSI-X interrupts with 3 vectors
Dec 12 17:03:36.406               ota_core.6930470                 main      0  audit: failed bms-1.1.0 bms OTA-0010 
Dec 12 17:03:36.406               ota_core.6930470                 main      0  bms: OTA-0010 Update precondition not fulfilled: safety function: vehicle must be parked (gear P, standstill)
Dec 12 17:04:04.333               ota_core.6930470                 main      0  audit: failed adas-1.1.0-segv adas OTA-0020 
Dec 12 17:04:04.333               ota_core.6930470                 main      0  adas: OTA-0020 Trial version crashed: trial worker terminated by signal 11
Dec 12 17:04:08.852               ota_core.6930470                 main      0  audit: failed adas-1.1.0-hang adas OTA-0021 
Dec 12 17:04:08.852               ota_core.6930470                 main      0  adas: OTA-0021 Trial version not responding: no answer for 699 ms
Dec 12 17:04:12.533               ota_core.6930470                 main      0  audit: failed adas-1.1.0-latency adas OTA-0022 
Dec 12 17:04:12.533               ota_core.6930470                 main      0  adas: OTA-0022 Trial version health check failed: 16 real-time deadline misses in 498 cycles during trial (allowed 4)
Dec 12 17:04:16.529               ota_core.6930470                 main      0  audit: failed adas-1.1.0-leak adas OTA-0022 
Dec 12 17:04:16.529               ota_core.6930470                 main      0  adas: OTA-0022 Trial version health check failed: memory grew by 2176 KiB during trial (limit 2048 KiB)
Dec 12 17:04:20.558               ota_core.6930470                 main      0  audit: failed adas-1.1.0-malicious adas SEC-0001 
Dec 12 17:04:20.558               ota_core.6930470                 main      0  adas: SEC-0001 Security violation by trial version: security: kill(vcu pid 6950955) denied: Operation not permitted
Dec 12 17:04:22.305               ota_core.6930470                 main      0  audit: failed hvac-1.1.0-tampered hvac OTA-0002 
Dec 12 17:04:22.305               ota_core.6930470                 main      0  hvac: OTA-0002 Package content mismatch: SHA-512 mismatch for payload/ecu-worker
Dec 12 17:04:22.906               ota_core.6930470                 main      0  audit: failed hvac-1.0.9-old hvac OTA-0003 
Dec 12 17:04:22.906               ota_core.6930470                 main      0  hvac: OTA-0003 Downgrade rejected: security version 0 is lower than installed 2
Dec 12 17:04:23.910               ota_core.6930470                 main      0  hvac: OTA-0026 Committed version crashed, restarted: slot B terminated by signal 11
Dec 12 17:04:23.911               ota_core.6930470                 main      0  audit: healed - hvac OTA-0026 
Dec 12 17:04:28.511               ota_core.6930470                 main      0  hvac: OTA-0027 Committed version hung, restarted: slot B: no answer for 1100 ms
Dec 12 17:04:28.513               ota_core.6930470                 main      0  audit: healed - hvac OTA-0027 
```
