#include <quickfix/Application.h>
#include <quickfix/Exceptions.h>
#include <quickfix/FileLog.h>
#include <quickfix/FileStore.h>
#include <quickfix/FixFields.h>
#include <quickfix/FixValues.h>
#include <quickfix/Message.h>
#include <quickfix/Session.h>
#include <quickfix/SessionID.h>
#include <quickfix/SessionSettings.h>
#include <quickfix/SocketAcceptor.h>
#include <quickfix/fix44/ExecutionReport.h>
#include <quickfix/fix44/OrderCancelReject.h>

#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <exception>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_map>

namespace {

volatile std::sig_atomic_t g_stop = 0;

void handle_signal(int) {
    g_stop = 1;
}

std::string make_start_stamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm utc_tm{};
    gmtime_r(&tt, &utc_tm);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02dT%02d%02d%02d%03lld",
                  utc_tm.tm_year + 1900,
                  utc_tm.tm_mon + 1,
                  utc_tm.tm_mday,
                  utc_tm.tm_hour,
                  utc_tm.tm_min,
                  utc_tm.tm_sec,
                  static_cast<long long>(ms.count()));
    return std::string(buf);
}

struct OrderRecord {
    std::string order_id;
    std::string cl_ord_id;
    std::string symbol;
    char side = '1';
    long long order_qty = 0;
    long long cum_qty = 0;
    long long leaves_qty = 0;
    std::string price_str;
    std::string avg_px_str;
    char ord_status = FIX::OrdStatus_NEW;
    bool resting = false;
};

class SimExchangeApp : public FIX::Application {
public:
    SimExchangeApp() : start_stamp_(make_start_stamp()) {}

    void onCreate(const FIX::SessionID&) override {}
    void onLogon(const FIX::SessionID&) override {}
    void onLogout(const FIX::SessionID&) override {}
    void toAdmin(FIX::Message&, const FIX::SessionID&) override {}

    void toApp(FIX::Message&, const FIX::SessionID&)
        throw(FIX::DoNotSend) override {}

    void fromAdmin(const FIX::Message&, const FIX::SessionID&)
        throw(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::RejectLogon) override {}

    void fromApp(const FIX::Message& message, const FIX::SessionID& session_id)
        throw(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::UnsupportedMessageType) override {
        FIX::MsgType msg_type;
        message.getHeader().getField(msg_type);
        const std::string& mt = msg_type.getValue();

        if (mt == "D") {
            handle_new_order(message, session_id);
        } else if (mt == "F") {
            handle_cancel_request(message, session_id);
        } else {
            throw FIX::UnsupportedMessageType();
        }
    }

private:
    std::string next_order_id() {
        ++order_seq_;
        return "E" + start_stamp_ + "-" + std::to_string(order_seq_);
    }

    std::string next_exec_id() {
        ++exec_seq_;
        return "X" + start_stamp_ + "-" + std::to_string(exec_seq_);
    }

    static long long parse_qty(const FIX::Message& message) {
        FIX::OrderQty qty;
        message.getField(qty);
        return std::llround(qty.getValue());
    }

    static void set_qty_and_price_fields(FIX44::ExecutionReport& er,
                                         long long order_qty,
                                         long long leaves_qty,
                                         long long cum_qty,
                                         const std::string& avg_px_str) {
        er.setField(FIX::OrderQty(static_cast<double>(order_qty)));
        er.setField(FIX::LeavesQty(static_cast<double>(leaves_qty)));
        er.setField(FIX::CumQty(static_cast<double>(cum_qty)));
        er.setField(FIX::FIELD::AvgPx, avg_px_str);
    }

    void send_exec_report(const FIX::SessionID& session_id,
                          const OrderRecord& ord,
                          char exec_type,
                          char ord_status,
                          const std::string& cl_ord_id,
                          const std::string& orig_cl_ord_id,
                          long long last_qty,
                          const std::string& last_px_str,
                          const std::string& text) {
        FIX44::ExecutionReport er(
            FIX::OrderID(ord.order_id),
            FIX::ExecID(next_exec_id()),
            FIX::ExecType(exec_type),
            FIX::OrdStatus(ord_status),
            FIX::Side(ord.side),
            FIX::LeavesQty(static_cast<double>(ord.leaves_qty)),
            FIX::CumQty(static_cast<double>(ord.cum_qty)),
            FIX::AvgPx(0.0)
        );
        er.setField(FIX::Symbol(ord.symbol));
        er.setField(FIX::ClOrdID(cl_ord_id));
        if (!orig_cl_ord_id.empty()) {
            er.setField(FIX::OrigClOrdID(orig_cl_ord_id));
        }
        set_qty_and_price_fields(er, ord.order_qty, ord.leaves_qty, ord.cum_qty, ord.avg_px_str);
        if (last_qty > 0) {
            er.setField(FIX::LastQty(static_cast<double>(last_qty)));
            er.setField(FIX::FIELD::LastPx, last_px_str);
        }
        if (!text.empty()) {
            er.setField(FIX::Text(text));
        }
        FIX::Session::sendToTarget(er, session_id);
    }

    void send_cancel_reject(const FIX::SessionID& session_id,
                            const std::string& order_id,
                            const std::string& cl_ord_id,
                            const std::string& orig_cl_ord_id,
                            char ord_status,
                            int reason,
                            const std::string& text) {
        FIX44::OrderCancelReject rej(
            FIX::OrderID(order_id),
            FIX::ClOrdID(cl_ord_id),
            FIX::OrigClOrdID(orig_cl_ord_id),
            FIX::OrdStatus(ord_status),
            FIX::CxlRejResponseTo(FIX::CxlRejResponseTo_ORDER_CANCEL_REQUEST)
        );
        rej.setField(FIX::CxlRejReason(reason));
        if (!text.empty()) {
            rej.setField(FIX::Text(text));
        }
        FIX::Session::sendToTarget(rej, session_id);
    }

    void handle_new_order(const FIX::Message& message, const FIX::SessionID& session_id) {
        FIX::ClOrdID cl_ord_id;
        FIX::Symbol symbol;
        FIX::Side side;
        message.getField(cl_ord_id);
        message.getField(symbol);
        message.getField(side);

        const long long qty = parse_qty(message);
        std::string price_str = "0";
        if (message.isSetField(FIX::FIELD::Price)) {
            price_str = message.getField(FIX::FIELD::Price);
        }

        OrderRecord ord;
        ord.order_id = next_order_id();
        ord.cl_ord_id = cl_ord_id.getValue();
        ord.symbol = symbol.getValue();
        ord.side = side.getValue();
        ord.order_qty = qty;
        ord.cum_qty = 0;
        ord.leaves_qty = 0;
        ord.price_str = price_str;
        ord.avg_px_str = "0";

        if (ord.symbol == "BAD") {
            ord.ord_status = FIX::OrdStatus_REJECTED;
            ord.resting = false;
            send_exec_report(session_id, ord,
                             FIX::ExecType_REJECTED,
                             FIX::OrdStatus_REJECTED,
                             ord.cl_ord_id, "", 0, "", "unknown symbol");
            return;
        }

        ord.leaves_qty = qty;
        ord.ord_status = FIX::OrdStatus_NEW;
        ord.resting = (qty > 100);
        send_exec_report(session_id, ord,
                         FIX::ExecType_NEW,
                         FIX::OrdStatus_NEW,
                         ord.cl_ord_id, "", 0, "", "");

        if (qty <= 100) {
            ord.cum_qty = qty;
            ord.leaves_qty = 0;
            ord.avg_px_str = price_str;
            ord.ord_status = FIX::OrdStatus_FILLED;
            ord.resting = false;
            orders_[ord.cl_ord_id] = ord;
            send_exec_report(session_id, ord,
                             FIX::ExecType_TRADE,
                             FIX::OrdStatus_FILLED,
                             ord.cl_ord_id, "", qty, price_str, "");
        } else {
            orders_[ord.cl_ord_id] = ord;
        }
    }

    void handle_cancel_request(const FIX::Message& message, const FIX::SessionID& session_id) {
        FIX::ClOrdID cl_ord_id;
        FIX::OrigClOrdID orig_cl_ord_id;
        message.getField(cl_ord_id);
        message.getField(orig_cl_ord_id);

        auto it = orders_.find(orig_cl_ord_id.getValue());
        if (it == orders_.end()) {
            send_cancel_reject(session_id,
                               "NONE",
                               cl_ord_id.getValue(),
                               orig_cl_ord_id.getValue(),
                               FIX::OrdStatus_REJECTED,
                               FIX::CxlRejReason_UNKNOWN_ORDER,
                               "unknown order");
            return;
        }

        OrderRecord& ord = it->second;
        if (!ord.resting) {
            send_cancel_reject(session_id,
                               ord.order_id,
                               cl_ord_id.getValue(),
                               orig_cl_ord_id.getValue(),
                               ord.ord_status,
                               FIX::CxlRejReason_TOO_LATE_TO_CANCEL,
                               "too late to cancel");
            return;
        }

        if (ord.symbol == "RACEP" && ord.leaves_qty > 100) {
            const long long fill_qty = 100;
            ord.cum_qty += fill_qty;
            ord.leaves_qty -= fill_qty;
            ord.avg_px_str = ord.price_str;
            ord.ord_status = FIX::OrdStatus_PARTIALLY_FILLED;
            send_exec_report(session_id, ord,
                             FIX::ExecType_TRADE,
                             FIX::OrdStatus_PARTIALLY_FILLED,
                             ord.cl_ord_id, "", fill_qty, ord.price_str, "");

            ord.leaves_qty = 0;
            ord.ord_status = FIX::OrdStatus_CANCELED;
            ord.resting = false;
            send_exec_report(session_id, ord,
                             FIX::ExecType_CANCELED,
                             FIX::OrdStatus_CANCELED,
                             cl_ord_id.getValue(), orig_cl_ord_id.getValue(), 0, "", "");
            return;
        }

        if (ord.symbol == "RACEF") {
            const long long fill_qty = ord.leaves_qty;
            ord.cum_qty += fill_qty;
            ord.leaves_qty = 0;
            ord.avg_px_str = ord.price_str;
            ord.ord_status = FIX::OrdStatus_FILLED;
            ord.resting = false;
            send_exec_report(session_id, ord,
                             FIX::ExecType_TRADE,
                             FIX::OrdStatus_FILLED,
                             ord.cl_ord_id, "", fill_qty, ord.price_str, "");

            send_cancel_reject(session_id,
                               ord.order_id,
                               cl_ord_id.getValue(),
                               orig_cl_ord_id.getValue(),
                               FIX::OrdStatus_FILLED,
                               FIX::CxlRejReason_TOO_LATE_TO_CANCEL,
                               "too late to cancel");
            return;
        }

        ord.leaves_qty = 0;
        ord.ord_status = FIX::OrdStatus_CANCELED;
        ord.resting = false;
        send_exec_report(session_id, ord,
                         FIX::ExecType_CANCELED,
                         FIX::OrdStatus_CANCELED,
                         cl_ord_id.getValue(), orig_cl_ord_id.getValue(), 0, "", "");
    }

    std::string start_stamp_;
    std::uint64_t order_seq_ = 0;
    std::uint64_t exec_seq_ = 0;
    std::unordered_map<std::string, OrderRecord> orders_;
};

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: " << (argc > 0 ? argv[0] : "sim_exchange") << " <acceptor.cfg>\n";
        return 3;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    try {
        FIX::SessionSettings settings(argv[1]);
        SimExchangeApp app;
        FIX::FileStoreFactory store_factory(settings);
        FIX::FileLogFactory log_factory(settings);
        FIX::SocketAcceptor acceptor(app, store_factory, settings, log_factory);

        acceptor.start();
        std::cout << "sim_exchange started with " << argv[1] << std::endl;

        while (!g_stop) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        acceptor.stop();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "sim_exchange error: " << e.what() << "\n";
        return 3;
    }
}
