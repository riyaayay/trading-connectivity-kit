#include "orders.hpp"

#include <string>
#include <unordered_map>
#include <unordered_set>

namespace kit {

struct OrderStore::Impl {
    std::unordered_map<std::string, Order> orders;
    std::unordered_map<std::string, std::string> cancel_to_order;
    std::unordered_set<std::string> seen_exec_ids;

    Order* lookup_for_report(const Report& r) {
        if (!r.orig_cl_ord_id.empty()) {
            auto it = orders.find(r.orig_cl_ord_id);
            if (it != orders.end()) return &it->second;
        }
        if (!r.cl_ord_id.empty()) {
            auto it = orders.find(r.cl_ord_id);
            if (it != orders.end()) return &it->second;
            auto cit = cancel_to_order.find(r.cl_ord_id);
            if (cit != cancel_to_order.end()) {
                auto oit = orders.find(cit->second);
                if (oit != orders.end()) return &oit->second;
            }
        }
        return nullptr;
    }

    void add(const std::string& id, const std::string&, const std::string&,
             int qty, const std::string&) {
        Order ord;
        ord.cl_ord_id = id;
        ord.exec_state = "PENDING_NEW";
        ord.pending_cancel = false;
        ord.qty = qty;
        ord.cum = 0;
        ord.leaves = qty;
        orders[id] = std::move(ord);
    }

    std::string request_cancel(const std::string& id, const std::string& cancel_id) {
        auto it = orders.find(id);
        if (it == orders.end()) return "unknown_order";
        Order& ord = it->second;
        if (ord.exec_state != "NEW" && ord.exec_state != "PARTIAL") return "not_cancellable";
        if (ord.pending_cancel) return "cancel_already_pending";
        ord.pending_cancel = true;
        ord.cancel_id = cancel_id;
        cancel_to_order[cancel_id] = id;
        return "";
    }

    Events on_report(const Report& r) {
        if (!r.exec_id.empty()) {
            if (seen_exec_ids.count(r.exec_id) != 0) {
                return {};
            }
            seen_exec_ids.insert(r.exec_id);
        }

        Order* ord = lookup_for_report(r);
        if (ord == nullptr) {
            return {"unknown_order"};
        }

        Events out;
        const bool was_not_delivered = (ord->exec_state == "NOT_DELIVERED");
        const bool was_canceled_or_rejected =
            (ord->exec_state == "CANCELED" || ord->exec_state == "REJECTED");

        if (r.exec_type == '0') { // New
            if (ord->exec_state == "PENDING_NEW" || was_not_delivered) {
                ord->exec_state = "NEW";
                ord->cum = r.cum;
                ord->leaves = r.leaves;
                out.push_back("order_state");
            }
        } else if (r.exec_type == 'A' || r.exec_type == '6') {
            // Pending New / Pending Cancel: information only.
        } else if (r.exec_type == 'F') { // Trade / Fill
            if (ord->exec_state == "PENDING_NEW" || ord->exec_state == "NEW" ||
                ord->exec_state == "PARTIAL" || was_not_delivered ||
                was_canceled_or_rejected) {
                ord->cum = r.cum;
                ord->leaves = r.leaves;
                ord->exec_state = (r.leaves > 0) ? "PARTIAL" : "FILLED";
                // pending_cancel intentionally stays until cancel ack or reject.
                out.push_back("order_state");
            }
        } else if (r.exec_type == '4') { // Canceled
            if (ord->exec_state == "NEW" || ord->exec_state == "PARTIAL" || was_not_delivered) {
                ord->exec_state = "CANCELED";
                ord->pending_cancel = false;
                ord->cancel_id.clear();
                ord->cum = r.cum;
                ord->leaves = r.leaves;
                out.push_back("order_state");
            }
        } else if (r.exec_type == '8') { // Rejected
            if (ord->exec_state == "PENDING_NEW" || was_not_delivered) {
                ord->exec_state = "REJECTED";
                ord->pending_cancel = false;
                ord->cancel_id.clear();
                ord->cum = r.cum;
                ord->leaves = r.leaves;
                out.push_back("order_state");
            }
        }

        if (was_not_delivered || (r.exec_type == 'F' && was_canceled_or_rejected)) {
            out.push_back("unexpected_execution");
        }
        return out;
    }

    Events on_cancel_reject(const std::string& orig_id, int reason) {
        auto it = orders.find(orig_id);
        if (it == orders.end()) {
            return {"unknown_order"};
        }
        Order& ord = it->second;
        ord.pending_cancel = false;
        ord.cancel_id.clear();
        if (reason == 0 || reason == 1) {
            if (ord.exec_state == "NEW" || ord.exec_state == "PARTIAL") {
                return {"order_state_disputed"};
            }
            return {};
        }
        return {};
    }

    Events on_reject(const std::string& id) {
        auto it = orders.find(id);
        if (it == orders.end()) {
            return {"unknown_order"};
        }
        Order& ord = it->second;
        if (ord.exec_state == "PENDING_NEW") {
            ord.exec_state = "REJECTED";
            ord.pending_cancel = false;
            ord.cancel_id.clear();
            ord.leaves = 0;
            return {"order_state"};
        }
        return {};
    }

    Events mark_not_delivered(const std::string& id) {
        auto it = orders.find(id);
        if (it == orders.end()) {
            return {"unknown_order"};
        }
        Order& ord = it->second;
        if (ord.exec_state == "PENDING_NEW") {
            ord.exec_state = "NOT_DELIVERED";
            ord.pending_cancel = false;
            ord.cancel_id.clear();
            ord.leaves = 0;
            return {"order_not_delivered"};
        }
        return {};
    }

    Events cancel_not_delivered(const std::string& orig_id) {
        auto it = orders.find(orig_id);
        if (it == orders.end()) {
            return {"unknown_order"};
        }
        Order& ord = it->second;
        if (ord.pending_cancel) {
            ord.pending_cancel = false;
            ord.cancel_id.clear();
            // exec_state intentionally unchanged: original order is still live.
            return {"cancel_not_delivered"};
        }
        return {};
    }

    const Order* find(const std::string& id) const {
        auto it = orders.find(id);
        if (it == orders.end()) return nullptr;
        return &it->second;
    }
};

OrderStore::OrderStore() : p_(std::make_unique<Impl>()) {}
OrderStore::~OrderStore() = default;

void OrderStore::add(const std::string& id, const std::string& symbol,
                     const std::string& side, int qty, const std::string& price) {
    p_->add(id, symbol, side, qty, price);
}

std::string OrderStore::request_cancel(const std::string& id, const std::string& cancel_id) {
    return p_->request_cancel(id, cancel_id);
}

Events OrderStore::on_report(const Report& r) {
    return p_->on_report(r);
}

Events OrderStore::on_cancel_reject(const std::string& orig_id, int reason) {
    return p_->on_cancel_reject(orig_id, reason);
}

Events OrderStore::on_reject(const std::string& id) {
    return p_->on_reject(id);
}

Events OrderStore::mark_not_delivered(const std::string& id) {
    return p_->mark_not_delivered(id);
}

Events OrderStore::cancel_not_delivered(const std::string& orig_id) {
    return p_->cancel_not_delivered(orig_id);
}

const Order* OrderStore::find(const std::string& id) const {
    return p_->find(id);
}

} // namespace kit
