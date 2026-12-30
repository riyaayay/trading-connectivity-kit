#pragma once
#include <memory>
#include <string>
#include <vector>
namespace kit {
struct Order {
    std::string cl_ord_id, exec_state, cancel_id;
    bool pending_cancel = false;
    int qty = 0, cum = 0, leaves = 0;
    std::string shown() const {
        return pending_cancel && (exec_state == "NEW" || exec_state == "PARTIAL")
            ? "PENDING_CANCEL" : exec_state;
    }
};
struct Report { std::string cl_ord_id, orig_cl_ord_id, exec_id; char exec_type; int cum, leaves; };
using Events = std::vector<std::string>;       // event names from spec 7.2
class OrderStore {
public:
    OrderStore(); ~OrderStore();
    void add(const std::string& id, const std::string& symbol, const std::string& side,
             int qty, const std::string& price);
    std::string request_cancel(const std::string& id, const std::string& cancel_id); // "" or error
    Events on_report(const Report&);
    Events on_cancel_reject(const std::string& orig_id, int reason);
    Events on_reject(const std::string& id);
    Events mark_not_delivered(const std::string& id);
    Events cancel_not_delivered(const std::string& orig_id);
    const Order* find(const std::string& id) const;
private:
    struct Impl; std::unique_ptr<Impl> p_;
};
}