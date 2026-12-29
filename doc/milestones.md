# Project milestones

| # | Milestone | What it's about | Size | Lines of code |
|---|---|---|---|---|
| | **v0.1: Tiny VMM** | | | |
| 1 | First breath | A VM runs a few instructions and prints one character | Small | 200 |
| 2 | Custom OS | 64-bit mode, exceptions, timer, memory, test programs | Large | 2,000 |
| 3 | Boot Linux | Load a real kernel and reach a text shell | Medium | 1,000 |
| | **v0.2: Devices** | | | |
| 4 | Virtual disk | Virtio queue, safe reads and writes | Large | 1,500 |
| 5 | Network and command line | Virtio network, several VMs, `vmm` commands | Large | 2,000 |
| | **v0.3: Migration** | | | |
| 6 | Snapshots | Save a running VM and restore it exactly | Medium | 1,200 |
| 7 | Live migration | Move a running VM, and survive any failure halfway | Very large | 3,000 |
| | **v0.4: Detection** | | | |
| 8 | Fault lab | Three simulated hosts that you can make sick | Medium | 1,500 |
| 9 | Rules and automatic moves | Measure, find the sick host, move its VMs | Large | 2,000 |
| | **v0.5: ML** | | | |
| 10 | ML detector | Collect data, train, run in C, compare with rules | Large | 2,000 |
| | **v1.0: Product** | | | |
| 11 | Dashboard and security | Web dashboard, encryption, sandboxing | Large | 2,500 |
| 11b | A window | Manage VMs, the lab and sick hosts without the terminal | Medium | 2,000 |
| 12 | Final proof | Long tests, QEMU comparison, guide, [final report](final-report.md) | Medium | 1,000 |

*Line counts are rough estimates, including tests.*
