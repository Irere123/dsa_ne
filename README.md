# SmartParking — Kigali City Parking Management System

A console application in modern C++ that manages public parking: slot configuration, vehicle entry/exit, duration-based billing, and operational reporting. Fully in-memory (no database). Single source file, organised internally in clean layers.

## 1. Build and run

Any C++17 compiler:

```bash
g++ -std=c++17 -Wall -O2 -o smartpark smart_parking.cpp
./smartpark                       # Linux / macOS
smartpark.exe                     # Windows (MinGW)
```

Scripted sessions (optional):

```bash
./smartpark < demo_session.txt        # full feature walkthrough
./smartpark < invalid_session.txt     # ~50 malformed inputs, proves it never crashes
```

## 2. Tariffs

Default hourly rates (revisable at runtime from menu 11, with Y/N confirmation):

| Vehicle type | Hourly rate |
|--------------|-------------|
| Motorcycle   | 500 RWF     |
| Car          | 1,000 RWF   |
| Truck        | 2,000 RWF   |

Billing rules: fees are computed **only at exit**, at the rates active at that moment. Any started hour is charged in full (15 min -> 1 h; 1 h 20 min -> 2 h). Each completed transaction freezes its rate and fee, so later tariff changes never alter history.

## 3. Menu

| # | Function | # | Function |
|---|----------|---|----------|
| 1 | Add parking slot | 7 | Parked vehicles |
| 2 | Remove parking slot (Y/N confirm) | 8 | Transaction history (all / one plate) |
| 3 | All slots with status | 9 | Revenue report (per date + today) |
| 4 | Available slots by type | 10 | View tariffs |
| 5 | Vehicle entry (auto slot allocation; zone preference or ANY) | 11 | Update tariffs (Y/N confirm) |
| 6 | Vehicle exit & payment (prints receipt) | 12 | Adjust system clock |

The program starts with an initial lot layout of 9 slots (M1–M3 motorcycle, C1–C4 car, T1–T2 truck, zones A–C); in production this would come from a configuration file, and slots can be added/removed from the menu.

## 4. Architecture (single file, layered)

```
namespace parking
├── io::            input validation + date/money formatting helpers
├── domain          Vehicle (abstract) → Motorcycle / Car / Truck,
│                   ParkingSlot, Transaction, LinkedList<T>,
│                   SystemClock, TariffSchedule
├── ParkingService  business logic — no console I/O; returns result
│                   structs (EntryResult, ExitResult, views) to the UI
└── ConsoleApp      presentation layer — menus, prompts, tables, receipts
```

Separating the service from the console means the logic could be reused behind a GUI or web API unchanged — and it keeps validation, billing, and reporting independently testable.

## 5. Data structures and why

| Structure | Role | Justification |
|-----------|------|---------------|
| `unordered_map<string, ParkingSlot>` | all slots by unique ID | O(1) average insert/lookup/update/erase; key uniqueness enforces unique slot IDs |
| `map<VehicleType, set<string>>` | free slots per type | O(log n) take/release/remove; ordered traversal gives fair lowest-ID-first allocation |
| `unordered_map<string, ActiveTicket>` | parked vehicles by plate | O(1) duplicate-parking check at entry; O(1) lookup/erase at exit |
| custom `LinkedList<Transaction>` | transaction history | append-only O(1) tail insert, sequential O(n) traversal for reports; pointer-based insertion/traversal implemented manually |
| `map<string, DayRevenue>` | revenue report | red-black tree aggregates and sorts revenue by date automatically |

OOP: abstract `Vehicle` with virtual dispatch (inheritance/polymorphism via a factory), encapsulated state in every class, and clear separation of concerns between layers.

## 6. Input validation — crash-proof by design

No raw `cin >>` anywhere; every value is read as a full line, parsed, and validated, with re-prompts until valid:

- Numbers: rejects text, `12abc`, negatives, out-of-range, overflow, `inf`/`nan`/`1e400`; prices bounded 1–1,000,000 RWF/h.
- Plates 3–10 and slot IDs 2–8 and zones 1–5 alphanumeric characters only, normalised to uppercase; `ANY` is reserved as the zone wildcard.
- Duplicate plates are refused immediately after the plate prompt (fail fast); full lots, unknown plates at exit, occupied/unknown slots at removal all produce clear messages.
- Lines over 200 characters are rejected; end-of-input (Ctrl+D / Ctrl+Z) shuts down cleanly.
- Destructive actions (slot removal, tariff change) require Y/N confirmation.

Verified with a ~50-input malformed-input session and rebuilt under AddressSanitizer/UBSanitizer with zero reported errors.