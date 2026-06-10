// ============================================================================
//  SmartParking — Parking Management Console Application
//  Kigali City public parking: slot configuration, vehicle entry/exit,
//  duration-based billing, and operational reporting.
//
//  Build:   g++ -std=c++17 -Wall -O2 -o smartpark smart_parking.cpp
//  Run:     ./smartpark
//
//  The application is fully in-memory (no database) and is organised in
//  layers inside this single translation unit:
//
//      parking::io          console input/validation and formatting helpers
//      parking (domain)     Vehicle hierarchy, ParkingSlot, Transaction,
//                           LinkedList, SystemClock, TariffSchedule
//      parking::ParkingService   business logic — no console I/O inside
//      parking::ConsoleApp        presentation layer — menus and printing
//
//  Design notes (data structures):
//    * slots_            std::unordered_map<string, ParkingSlot>
//                        hash table keyed by the unique slot ID:
//                        O(1) average insert / lookup / update / erase.
//    * availableByType_  std::map<VehicleType, std::set<string>>
//                        one ordered set of free slot IDs per vehicle type:
//                        O(log n) take/release/remove, and in-order traversal
//                        yields fair, deterministic lowest-ID-first allocation.
//    * parked_           std::unordered_map<string, ActiveTicket>
//                        hash table keyed by plate: O(1) duplicate-parking
//                        check at entry, O(1) lookup and erase at exit.
//    * history_          custom singly linked list of Transactions:
//                        records are append-only (O(1) tail insert) and read
//                        sequentially for reports; random access is not needed.
//    * revenue report    std::map<string, DayRevenue> (red-black tree) built
//                        on demand — aggregates and sorts revenue by date.
//
//  Tariffs: default hourly rates are Motorcycle 500 RWF, Car 1,000 RWF and
//  Truck 2,000 RWF. Rates can be revised at runtime; fees are computed at
//  exit using the rates active at that moment, and completed transactions
//  are never affected by a later tariff change.
// ============================================================================

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace parking {

// ============================================================================
//  parking::io — console input, strict validation, and output formatting
// ============================================================================
namespace io {

inline std::string trim(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

inline std::string toUpper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::toupper);
    return s;
}

/// Reads one full line. Terminates cleanly on end-of-input; rejects
/// oversized input so the rest of the pipeline never sees it.
inline std::string readLine(const std::string& prompt) {
    std::cout << prompt;
    std::string line;
    if (!std::getline(std::cin, line)) {
        std::cout << "\n[input closed] Shutting down.\n";
        std::exit(0);
    }
    if (line.size() > 200) {
        std::cout << "  [!] Input too long (max 200 characters).\n";
        return "";
    }
    return trim(line);
}

/// Re-prompts until a whole number within [lo, hi] is entered.
/// Rejects text, mixed input ("12abc"), overflow and out-of-range values.
inline int readIntInRange(const std::string& prompt, int lo, int hi) {
    while (true) {
        std::istringstream ss(readLine(prompt));
        int value;
        char extra;
        if ((ss >> value) && !(ss >> extra) && value >= lo && value <= hi)
            return value;
        std::cout << "  [!] Enter a whole number between " << lo << " and "
                  << hi << ".\n";
    }
}

/// Re-prompts until a finite number within [lo, hi] is entered.
/// Rejects text, "inf", "nan", overflow and out-of-range values.
inline double readDoubleInRange(const std::string& prompt, double lo,
                                double hi) {
    while (true) {
        std::istringstream ss(readLine(prompt));
        double value;
        char extra;
        if ((ss >> value) && !(ss >> extra) && std::isfinite(value) &&
            value >= lo && value <= hi)
            return value;
        std::cout << "  [!] Enter a number between " << std::fixed
                  << std::setprecision(0) << lo << " and " << hi << ".\n";
    }
}

/// True when s contains only letters and digits, minLen..maxLen characters.
inline bool isAlnumCode(const std::string& s, std::size_t minLen,
                        std::size_t maxLen) {
    if (s.size() < minLen || s.size() > maxLen) return false;
    for (const char c : s)
        if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    return true;
}

/// Re-prompts until a valid alphanumeric code is entered (plate numbers,
/// slot IDs, zones). Returned in uppercase.
inline std::string readCode(const std::string& prompt, const std::string& label,
                            std::size_t minLen, std::size_t maxLen) {
    while (true) {
        const std::string s = toUpper(readLine(prompt));
        if (isAlnumCode(s, minLen, maxLen)) return s;
        std::cout << "  [!] Invalid " << label << ": use " << minLen << "-"
                  << maxLen << " letters/digits, no spaces or symbols.\n";
    }
}

/// Strict yes/no confirmation for sensitive operations.
inline bool confirm(const std::string& prompt) {
    while (true) {
        const std::string s = toUpper(readLine(prompt));
        if (s == "Y" || s == "YES") return true;
        if (s == "N" || s == "NO") return false;
        std::cout << "  [!] Please answer Y or N.\n";
    }
}

inline std::string formatDateTime(std::time_t t) {
    char buf[32];
    const std::tm* lt = std::localtime(&t);
    if (!lt) return "(invalid time)";
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", lt);
    return buf;
}

inline std::string formatDate(std::time_t t) {
    char buf[16];
    const std::tm* lt = std::localtime(&t);
    if (!lt) return "(invalid)";
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", lt);
    return buf;
}

inline std::string money(double amount) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(0) << amount << " RWF";
    return os.str();
}

}  // namespace io

// ============================================================================
//  Domain model
// ============================================================================

enum class VehicleType { Motorcycle = 1, Car = 2, Truck = 3 };

inline std::string toString(VehicleType type) {
    switch (type) {
        case VehicleType::Motorcycle: return "Motorcycle";
        case VehicleType::Car:        return "Car";
        default:                      return "Truck";
    }
}

/// Abstract base class; concrete vehicles are handled polymorphically
/// through base-class pointers created by makeVehicle().
class Vehicle {
public:
    explicit Vehicle(std::string plate) : plate_(std::move(plate)) {}
    virtual ~Vehicle() = default;

    const std::string& plate() const { return plate_; }
    virtual VehicleType type() const = 0;

private:
    std::string plate_;
};

class Motorcycle final : public Vehicle {
public:
    using Vehicle::Vehicle;
    VehicleType type() const override { return VehicleType::Motorcycle; }
};

class Car final : public Vehicle {
public:
    using Vehicle::Vehicle;
    VehicleType type() const override { return VehicleType::Car; }
};

class Truck final : public Vehicle {
public:
    using Vehicle::Vehicle;
    VehicleType type() const override { return VehicleType::Truck; }
};

inline std::shared_ptr<Vehicle> makeVehicle(VehicleType type,
                                            const std::string& plate) {
    switch (type) {
        case VehicleType::Motorcycle: return std::make_shared<Motorcycle>(plate);
        case VehicleType::Car:        return std::make_shared<Car>(plate);
        default:                      return std::make_shared<Truck>(plate);
    }
}

/// One physical parking space.
class ParkingSlot {
public:
    ParkingSlot() = default;
    ParkingSlot(std::string id, VehicleType type, std::string zone)
        : id_(std::move(id)), type_(type), zone_(std::move(zone)) {}

    const std::string& id() const { return id_; }
    VehicleType type() const { return type_; }
    const std::string& zone() const { return zone_; }
    bool occupied() const { return occupied_; }
    const std::string& occupantPlate() const { return occupantPlate_; }

    void occupy(const std::string& plate) {
        occupied_ = true;
        occupantPlate_ = plate;
    }
    void release() {
        occupied_ = false;
        occupantPlate_.clear();
    }

private:
    std::string id_;
    VehicleType type_ = VehicleType::Car;
    std::string zone_;
    bool occupied_ = false;
    std::string occupantPlate_;
};

/// A vehicle currently inside the parking.
struct ActiveTicket {
    std::shared_ptr<Vehicle> vehicle;
    std::string slotId;
    std::time_t entryTime = 0;
};

/// A completed, immutable parking record. The fee and rate are frozen at
/// exit time, so later tariff changes can never alter past transactions.
struct Transaction {
    std::string plate;
    VehicleType vehicleType = VehicleType::Car;
    std::string slotId;
    std::time_t entryTime = 0;
    std::time_t exitTime = 0;
    int billedHours = 0;
    double rateApplied = 0.0;
    double fee = 0.0;
};

/// Minimal singly linked list used for the append-only transaction history.
template <typename T>
class LinkedList {
public:
    LinkedList() = default;
    ~LinkedList() {
        Node* cur = head_;
        while (cur) {
            Node* next = cur->next;
            delete cur;
            cur = next;
        }
    }
    LinkedList(const LinkedList&) = delete;
    LinkedList& operator=(const LinkedList&) = delete;

    /// O(1) insertion at the tail.
    void pushBack(const T& value) {
        Node* node = new Node(value);
        if (!head_) {
            head_ = tail_ = node;
        } else {
            tail_->next = node;
            tail_ = node;
        }
        ++size_;
    }

    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

    /// O(n) traversal: visits each record in insertion order.
    template <typename Fn>
    void forEach(Fn visit) const {
        for (const Node* cur = head_; cur; cur = cur->next) visit(cur->data);
    }

private:
    struct Node {
        explicit Node(const T& d) : data(d) {}
        T data;
        Node* next = nullptr;
    };
    Node* head_ = nullptr;
    Node* tail_ = nullptr;
    std::size_t size_ = 0;
};

/// Wall-clock time with an adjustable offset, so operations staff can
/// correct the system clock without restarting the service.
class SystemClock {
public:
    std::time_t now() const { return std::time(nullptr) + offsetSeconds_; }
    void advanceMinutes(long minutes) { offsetSeconds_ += minutes * 60L; }

private:
    long offsetSeconds_ = 0;
};

/// Hourly tariffs per vehicle type, revisable at runtime. A tariff change
/// affects only future exits; completed transactions are never modified.
class TariffSchedule {
public:
    TariffSchedule() {
        rates_[VehicleType::Motorcycle] = 500.0;
        rates_[VehicleType::Car] = 1000.0;
        rates_[VehicleType::Truck] = 2000.0;
    }

    bool isConfigured(VehicleType type) const { return rates_.count(type) > 0; }
    double rate(VehicleType type) const { return rates_.at(type); }
    void setRate(VehicleType type, double ratePerHour) {
        rates_[type] = ratePerHour;
    }
    const std::map<VehicleType, double>& all() const { return rates_; }

private:
    std::map<VehicleType, double> rates_;
};

// ============================================================================
//  ParkingService — business logic layer (performs no console I/O)
// ============================================================================

struct EntryResult {
    bool ok = false;
    std::string error;
    std::string slotId;
    std::string zone;
    std::time_t entryTime = 0;
    bool usedFallbackZone = false;  // preferred zone was full
};

struct ExitResult {
    bool ok = false;
    std::string error;
    Transaction record;
    double parkedMinutes = 0.0;
};

struct ParkedVehicleView {
    std::string plate;
    VehicleType type = VehicleType::Car;
    std::string slotId;
    std::time_t entryTime = 0;
};

struct DayRevenue {
    int exits = 0;
    double total = 0.0;
};

class ParkingService {
public:
    static constexpr const char* kAnyZone = "ANY";

    // ---- slot configuration -------------------------------------------------
    std::string addSlot(const std::string& id, VehicleType type,
                        const std::string& zone) {
        if (slots_.count(id))
            return "Slot '" + id + "' already exists; slot IDs must be unique.";
        if (zone == kAnyZone)
            return "'" + std::string(kAnyZone) +
                   "' is reserved and cannot be used as a zone name.";
        slots_.emplace(id, ParkingSlot(id, type, zone));   // O(1) insert
        availableByType_[type].insert(id);                 // O(log n)
        return {};
    }

    const ParkingSlot* findSlot(const std::string& id) const {
        const auto it = slots_.find(id);                   // O(1) lookup
        return it == slots_.end() ? nullptr : &it->second;
    }

    std::string removeSlot(const std::string& id) {
        const auto it = slots_.find(id);
        if (it == slots_.end()) return "No slot with ID '" + id + "' exists.";
        if (it->second.occupied())
            return "Slot " + id + " is occupied by " +
                   it->second.occupantPlate() + " and cannot be removed now.";
        availableByType_[it->second.type()].erase(id);     // O(log n)
        slots_.erase(it);                                  // O(1)
        return {};
    }

    std::vector<ParkingSlot> slotsSorted() const {
        std::vector<ParkingSlot> out;
        out.reserve(slots_.size());
        for (const auto& kv : slots_) out.push_back(kv.second);
        std::sort(out.begin(), out.end(),
                  [](const ParkingSlot& a, const ParkingSlot& b) {
                      return a.id() < b.id();
                  });
        return out;
    }

    std::map<VehicleType, std::vector<const ParkingSlot*>> availableSlots()
        const {
        std::map<VehicleType, std::vector<const ParkingSlot*>> out;
        for (const auto& kv : availableByType_) {
            auto& list = out[kv.first];
            for (const std::string& id : kv.second)        // ordered traversal
                list.push_back(&slots_.at(id));
        }
        return out;
    }

    std::size_t slotCount() const { return slots_.size(); }

    // ---- vehicle entry ------------------------------------------------------
    /// Slot ID the plate is currently parked in, or empty if not parked.
    std::string parkedSlotOf(const std::string& plate) const {
        const auto it = parked_.find(plate);               // O(1) lookup
        return it == parked_.end() ? std::string() : it->second.slotId;
    }

    EntryResult registerEntry(const std::string& plate, VehicleType type,
                              const std::string& zonePreference) {
        EntryResult result;
        const auto it = parked_.find(plate);               // O(1) check
        if (it != parked_.end()) {
            result.error = "Vehicle " + plate + " is already parked (slot " +
                           it->second.slotId +
                           "); a vehicle cannot be parked twice at once.";
            return result;
        }
        if (!tariffs_.isConfigured(type)) {
            result.error = "No tariff is configured for " + toString(type) +
                           "s; entry refused until the rate is set.";
            return result;
        }

        std::string slotId = findFreeSlot(type, zonePreference);
        if (slotId.empty() && zonePreference != kAnyZone) {
            slotId = findFreeSlot(type, kAnyZone);
            result.usedFallbackZone = !slotId.empty();
        }
        if (slotId.empty()) {
            result.error = "No available parking slot for a " + toString(type) +
                           " at the moment.";
            return result;
        }

        ParkingSlot& slot = slots_.at(slotId);
        slot.occupy(plate);
        availableByType_[type].erase(slotId);              // O(log n)
        const std::time_t now = clock_.now();
        parked_[plate] = ActiveTicket{makeVehicle(type, plate), slotId, now};

        result.ok = true;
        result.slotId = slotId;
        result.zone = slot.zone();
        result.entryTime = now;
        return result;
    }

    // ---- vehicle exit & billing ----------------------------------------------
    ExitResult registerExit(const std::string& plate) {
        ExitResult result;
        const auto it = parked_.find(plate);               // O(1) lookup
        if (it == parked_.end()) {
            result.error = "Vehicle " + plate + " is not currently parked.";
            return result;
        }
        const ActiveTicket& ticket = it->second;
        const VehicleType type = ticket.vehicle->type();
        if (!tariffs_.isConfigured(type)) {
            result.error = "No tariff is configured for " + toString(type) +
                           "s; set the rate before processing this exit.";
            return result;
        }

        const std::time_t exitTime = clock_.now();
        const int hours = billedHours(ticket.entryTime, exitTime);
        const double rate = tariffs_.rate(type);           // current rate

        Transaction tx;
        tx.plate = plate;
        tx.vehicleType = type;
        tx.slotId = ticket.slotId;
        tx.entryTime = ticket.entryTime;
        tx.exitTime = exitTime;
        tx.billedHours = hours;
        tx.rateApplied = rate;
        tx.fee = hours * rate;

        ParkingSlot& slot = slots_.at(ticket.slotId);
        slot.release();
        availableByType_[type].insert(ticket.slotId);      // O(log n)
        history_.pushBack(tx);                             // O(1) append
        result.parkedMinutes = std::difftime(exitTime, ticket.entryTime) / 60.0;
        parked_.erase(it);                                 // O(1) erase

        result.ok = true;
        result.record = tx;
        return result;
    }

    // ---- queries & reports ----------------------------------------------------
    std::vector<ParkedVehicleView> parkedVehicles() const {
        std::vector<ParkedVehicleView> out;
        out.reserve(parked_.size());
        for (const auto& kv : parked_)
            out.push_back({kv.first, kv.second.vehicle->type(),
                           kv.second.slotId, kv.second.entryTime});
        std::sort(out.begin(), out.end(),
                  [](const ParkedVehicleView& a, const ParkedVehicleView& b) {
                      return a.plate < b.plate;
                  });
        return out;
    }

    bool hasHistory() const { return !history_.empty(); }

    template <typename Fn>
    void forEachTransaction(Fn visit) const {
        history_.forEach(visit);
    }

    std::map<std::string, DayRevenue> revenueByDate() const {
        std::map<std::string, DayRevenue> out;             // sorted by date
        history_.forEach([&out](const Transaction& tx) {
            DayRevenue& day = out[io::formatDate(tx.exitTime)];
            day.exits += 1;
            day.total += tx.fee;
        });
        return out;
    }

    // ---- tariffs & clock --------------------------------------------------------
    const TariffSchedule& tariffs() const { return tariffs_; }
    void setTariff(VehicleType type, double ratePerHour) {
        tariffs_.setRate(type, ratePerHour);
    }

    std::time_t now() const { return clock_.now(); }
    void advanceClockMinutes(long minutes) { clock_.advanceMinutes(minutes); }

private:
    /// Billing rule: any started hour is charged in full (minimum one hour).
    static int billedHours(std::time_t entry, std::time_t exit) {
        double seconds = std::difftime(exit, entry);
        if (seconds < 0) seconds = 0;
        const int hours = static_cast<int>(std::ceil(seconds / 3600.0));
        return hours < 1 ? 1 : hours;
    }

    /// Lowest-ID free slot of the requested type, optionally within one zone.
    std::string findFreeSlot(VehicleType type,
                             const std::string& zonePreference) const {
        const auto it = availableByType_.find(type);
        if (it == availableByType_.end()) return {};
        for (const std::string& id : it->second) {         // ordered traversal
            if (zonePreference == kAnyZone ||
                slots_.at(id).zone() == zonePreference)
                return id;
        }
        return {};
    }

    std::unordered_map<std::string, ParkingSlot> slots_;
    std::map<VehicleType, std::set<std::string>> availableByType_;
    std::unordered_map<std::string, ActiveTicket> parked_;
    LinkedList<Transaction> history_;
    TariffSchedule tariffs_;
    SystemClock clock_;
};

// ============================================================================
//  ConsoleApp — presentation layer (menus, prompts, printing)
// ============================================================================

class ConsoleApp {
public:
    int run() {
        printWelcome();
        loadInitialLayout();
        std::cout << "Hourly tariffs: Motorcycle 500, Car 1000, Truck 2000 RWF"
                  << " (menu 11 to revise).\n";

        while (true) {
            printMenu();
            switch (io::readIntInRange("Select an option [0-12]: ", 0, 12)) {
                case 1:  addSlot(); break;
                case 2:  removeSlot(); break;
                case 3:  showAllSlots(); break;
                case 4:  showAvailableSlots(); break;
                case 5:  vehicleEntry(); break;
                case 6:  vehicleExit(); break;
                case 7:  showParkedVehicles(); break;
                case 8:  showHistory(); break;
                case 9:  showRevenue(); break;
                case 10: showTariffs(); break;
                case 11: updateTariff(); break;
                case 12: adjustClock(); break;
                case 0:
                    std::cout << "\nSmartParking shutting down. Goodbye.\n";
                    return 0;
            }
        }
    }

private:
    // ---- startup ---------------------------------------------------------------
    void printWelcome() const {
        std::cout
            << "============================================================\n"
            << "   SmartParking — Kigali City Parking Management System\n"
            << "============================================================\n";
    }

    /// Initial lot layout. In production this would come from a
    /// configuration file; slots can also be managed from the menu.
    void loadInitialLayout() {
        const struct { const char* id; VehicleType type; const char* zone; }
        layout[] = {
            {"M1", VehicleType::Motorcycle, "A"},
            {"M2", VehicleType::Motorcycle, "A"},
            {"M3", VehicleType::Motorcycle, "B"},
            {"C1", VehicleType::Car, "A"},
            {"C2", VehicleType::Car, "A"},
            {"C3", VehicleType::Car, "B"},
            {"C4", VehicleType::Car, "B"},
            {"T1", VehicleType::Truck, "C"},
            {"T2", VehicleType::Truck, "C"},
        };
        for (const auto& s : layout) service_.addSlot(s.id, s.type, s.zone);
        std::cout << "Initial lot layout loaded: " << service_.slotCount()
                  << " slots across zones A, B and C.\n";
    }

    // ---- menu --------------------------------------------------------------------
    void printMenu() const {
        std::cout
            << "\n------------------------------------------------------------\n"
            << "  1.  Add parking slot          7.  Parked vehicles\n"
            << "  2.  Remove parking slot       8.  Transaction history\n"
            << "  3.  All slots                 9.  Revenue report\n"
            << "  4.  Available slots           10. View tariffs\n"
            << "  5.  Vehicle entry             11. Update tariffs\n"
            << "  6.  Vehicle exit & payment    12. Adjust system clock\n"
            << "  0.  Exit\n"
            << "------------------------------------------------------------\n";
    }

    static VehicleType askVehicleType(const std::string& prompt) {
        std::cout << "    1) Motorcycle  2) Car  3) Truck\n";
        return static_cast<VehicleType>(io::readIntInRange(prompt, 1, 3));
    }

    // ---- slot management -----------------------------------------------------------
    void addSlot() {
        std::cout << "\n--- ADD PARKING SLOT ---\n";
        const std::string id =
            io::readCode("  Slot ID (e.g. C5): ", "slot ID", 2, 8);
        const VehicleType type = askVehicleType("  Supported vehicle type [1-3]: ");
        std::string zone;
        while (true) {
            zone = io::readCode("  Zone (e.g. A): ", "zone", 1, 5);
            if (zone != ParkingService::kAnyZone) break;
            std::cout << "  [!] 'ANY' is reserved and cannot be a zone name.\n";
        }
        const std::string error = service_.addSlot(id, type, zone);
        if (!error.empty())
            std::cout << "  [!] " << error << "\n";
        else
            std::cout << "  [OK] Slot " << id << " (" << toString(type)
                      << ", zone " << zone << ") created — available.\n";
    }

    void removeSlot() {
        std::cout << "\n--- REMOVE PARKING SLOT ---\n";
        const std::string id =
            io::readCode("  Slot ID to remove: ", "slot ID", 2, 8);
        const ParkingSlot* slot = service_.findSlot(id);
        if (!slot) {
            std::cout << "  [!] No slot with ID '" << id << "' exists.\n";
            return;
        }
        if (slot->occupied()) {
            std::cout << "  [!] Slot " << id << " is occupied by "
                      << slot->occupantPlate() << " and cannot be removed.\n";
            return;
        }
        if (!io::confirm("  Confirm removal of slot " + id + " [Y/N]: ")) {
            std::cout << "  Removal cancelled.\n";
            return;
        }
        const std::string error = service_.removeSlot(id);
        if (!error.empty())
            std::cout << "  [!] " << error << "\n";
        else
            std::cout << "  [OK] Slot " << id << " removed.\n";
    }

    void showAllSlots() const {
        const auto slots = service_.slotsSorted();
        std::cout << "\n--- ALL PARKING SLOTS (" << slots.size() << ") ---\n";
        if (slots.empty()) {
            std::cout << "  (no slots configured)\n";
            return;
        }
        std::cout << "  " << std::left << std::setw(8) << "SLOT" << std::setw(13)
                  << "TYPE" << std::setw(7) << "ZONE" << std::setw(12)
                  << "STATUS" << "VEHICLE\n  " << std::string(50, '-') << "\n";
        for (const ParkingSlot& s : slots)
            std::cout << "  " << std::left << std::setw(8) << s.id()
                      << std::setw(13) << toString(s.type()) << std::setw(7)
                      << s.zone() << std::setw(12)
                      << (s.occupied() ? "OCCUPIED" : "AVAILABLE")
                      << (s.occupied() ? s.occupantPlate() : "-") << "\n";
    }

    void showAvailableSlots() const {
        std::cout << "\n--- AVAILABLE SLOTS ---\n";
        bool anyFree = false;
        for (const auto& kv : service_.availableSlots()) {
            std::cout << "  " << std::left << std::setw(12)
                      << toString(kv.first) << ": ";
            if (kv.second.empty()) {
                std::cout << "(none free)";
            } else {
                for (const ParkingSlot* s : kv.second)
                    std::cout << s->id() << "(" << s->zone() << ") ";
                anyFree = true;
            }
            std::cout << "\n";
        }
        if (!anyFree) std::cout << "  [!] The parking is completely full.\n";
    }

    // ---- entry / exit ---------------------------------------------------------------
    void vehicleEntry() {
        std::cout << "\n--- VEHICLE ENTRY ---\n";
        const std::string plate =
            io::readCode("  Vehicle plate number: ", "plate number", 3, 10);
        const std::string existingSlot = service_.parkedSlotOf(plate);
        if (!existingSlot.empty()) {       // fail fast: don't ask for more input
            std::cout << "  [!] Vehicle " << plate << " is already parked (slot "
                      << existingSlot
                      << "); a vehicle cannot be parked twice at once.\n";
            return;
        }
        const VehicleType type = askVehicleType("  Vehicle type [1-3]: ");
        const std::string zone =
            io::readCode("  Preferred zone (or ANY): ", "zone", 1, 5);

        const EntryResult r = service_.registerEntry(plate, type, zone);
        if (!r.ok) {
            std::cout << "  [!] " << r.error << "\n";
            return;
        }
        if (r.usedFallbackZone)
            std::cout << "  Zone " << zone
                      << " is full — allocated in another zone instead.\n";
        std::cout << "  [OK] " << toString(type) << " " << plate
                  << " allocated to slot " << r.slotId << " (zone " << r.zone
                  << ")\n       Entry time: " << io::formatDateTime(r.entryTime)
                  << "\n";
    }

    void vehicleExit() {
        std::cout << "\n--- VEHICLE EXIT & PAYMENT ---\n";
        const std::string plate =
            io::readCode("  Vehicle plate number: ", "plate number", 3, 10);
        const ExitResult r = service_.registerExit(plate);
        if (!r.ok) {
            std::cout << "  [!] " << r.error << "\n";
            return;
        }
        const Transaction& tx = r.record;
        std::cout << "\n  ================ PARKING RECEIPT ================\n"
                  << "   Plate        : " << tx.plate << "\n"
                  << "   Vehicle type : " << toString(tx.vehicleType) << "\n"
                  << "   Slot released: " << tx.slotId << "\n"
                  << "   Entry time   : " << io::formatDateTime(tx.entryTime)
                  << "\n"
                  << "   Exit time    : " << io::formatDateTime(tx.exitTime)
                  << "\n"
                  << "   Duration     : " << std::fixed << std::setprecision(0)
                  << r.parkedMinutes << " min  ->  billed " << tx.billedHours
                  << " hour(s)\n"
                  << "   Rate applied : " << io::money(tx.rateApplied)
                  << " / hour\n"
                  << "   TOTAL FEE    : " << io::money(tx.fee) << "\n"
                  << "  =================================================\n";
    }

    // ---- reports --------------------------------------------------------------------
    void showParkedVehicles() const {
        const auto parked = service_.parkedVehicles();
        std::cout << "\n--- PARKED VEHICLES (" << parked.size() << ") ---\n";
        if (parked.empty()) {
            std::cout << "  (none)\n";
            return;
        }
        std::cout << "  " << std::left << std::setw(12) << "PLATE"
                  << std::setw(13) << "TYPE" << std::setw(8) << "SLOT"
                  << "ENTRY TIME\n  " << std::string(52, '-') << "\n";
        for (const ParkedVehicleView& v : parked)
            std::cout << "  " << std::left << std::setw(12) << v.plate
                      << std::setw(13) << toString(v.type) << std::setw(8)
                      << v.slotId << io::formatDateTime(v.entryTime) << "\n";
    }

    void printTransactionRow(const Transaction& tx) const {
        std::cout << "  " << std::left << std::setw(12) << tx.plate
                  << std::setw(13) << toString(tx.vehicleType) << std::setw(6)
                  << tx.slotId << std::setw(21)
                  << io::formatDateTime(tx.entryTime) << std::setw(21)
                  << io::formatDateTime(tx.exitTime) << std::setw(5)
                  << tx.billedHours << io::money(tx.fee) << "\n";
    }

    void showHistory() const {
        std::cout << "\n--- TRANSACTION HISTORY ---\n";
        if (!service_.hasHistory()) {
            std::cout << "  (no completed transactions yet)\n";
            return;
        }
        std::cout << "    1) Full history   2) One plate only\n";
        const int choice = io::readIntInRange("  Choose [1-2]: ", 1, 2);
        const std::string filter =
            (choice == 2)
                ? io::readCode("  Plate number: ", "plate number", 3, 10)
                : std::string();

        std::cout << "\n  " << std::left << std::setw(12) << "PLATE"
                  << std::setw(13) << "TYPE" << std::setw(6) << "SLOT"
                  << std::setw(21) << "ENTRY" << std::setw(21) << "EXIT"
                  << std::setw(5) << "HRS" << "FEE\n  " << std::string(88, '-')
                  << "\n";
        int shown = 0;
        service_.forEachTransaction([&](const Transaction& tx) {
            if (filter.empty() || tx.plate == filter) {
                printTransactionRow(tx);
                ++shown;
            }
        });
        if (shown == 0)
            std::cout << "  (no records found for " << filter << ")\n";
        else
            std::cout << "  " << shown << " record(s).\n";
    }

    void showRevenue() const {
        std::cout << "\n--- REVENUE REPORT ---\n";
        const auto byDate = service_.revenueByDate();
        if (byDate.empty()) {
            std::cout << "  (no revenue collected yet)\n";
            return;
        }
        std::cout << "  " << std::left << std::setw(14) << "DATE"
                  << std::setw(10) << "EXITS" << "REVENUE\n  "
                  << std::string(36, '-') << "\n";
        for (const auto& kv : byDate)
            std::cout << "  " << std::left << std::setw(14) << kv.first
                      << std::setw(10) << kv.second.exits
                      << io::money(kv.second.total) << "\n";
        const std::string today = io::formatDate(service_.now());
        const auto it = byDate.find(today);
        std::cout << "  " << std::string(36, '-') << "\n  TODAY (" << today
                  << "): "
                  << io::money(it == byDate.end() ? 0.0 : it->second.total)
                  << "\n";
    }

    // ---- tariffs & maintenance ---------------------------------------------------------
    void showTariffs() const {
        std::cout << "\n--- HOURLY TARIFFS ---\n";
        for (const auto& kv : service_.tariffs().all())
            std::cout << "  " << std::left << std::setw(12)
                      << toString(kv.first) << ": " << io::money(kv.second)
                      << " / hour\n";
    }

    void updateTariff() {
        std::cout << "\n--- UPDATE TARIFF ---\n";
        showTariffs();
        const VehicleType type = askVehicleType("  Vehicle type to update [1-3]: ");
        const double current = service_.tariffs().rate(type);
        const double next = io::readDoubleInRange(
            "  New hourly rate (RWF, 1 - 1000000): ", 1.0, 1000000.0);
        if (!io::confirm("  Confirm changing " + toString(type) + " from " +
                         io::money(current) + " to " + io::money(next) +
                         " per hour [Y/N]: ")) {
            std::cout << "  Tariff unchanged.\n";
            return;
        }
        service_.setTariff(type, next);
        std::cout << "  [OK] " << toString(type) << " tariff is now "
                  << io::money(next)
                  << " per hour. Vehicles exiting from now on pay the new\n"
                  << "  rate; completed transactions are not affected.\n";
    }

    void adjustClock() {
        std::cout << "\n--- ADJUST SYSTEM CLOCK ---\n";
        const int minutes =
            io::readIntInRange("  Minutes to advance [1-100000]: ", 1, 100000);
        service_.advanceClockMinutes(minutes);
        std::cout << "  [OK] Clock advanced " << minutes
                  << " minute(s). System time: "
                  << io::formatDateTime(service_.now()) << "\n";
    }

    ParkingService service_;
};

}  // namespace parking

int main() {
    parking::ConsoleApp app;
    return app.run();
}