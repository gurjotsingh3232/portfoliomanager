#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <map>
#include <iomanip>
#include <sstream>
#include <ctime>
#include <curl/curl.h>
#include <sqlite3.h>
#include <nlohmann/json.hpp>

using json = nlohmann::json;
using namespace std;

// Callback function for curl to write response data
size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    ((string*)userp)->append((char*)contents, size * nmemb);
    return size * nmemb;
}

// Currency Converter
class CurrencyConverter {
public:
    // Fetch live USD to INR rate from exchangerate-api.com (free, no key required)
    double fetchUSDtoINR() {
        CURL* curl = curl_easy_init();
        if (!curl) return -1.0;

        string readBuffer;
        string url = "https://api.exchangerate-api.com/v4/latest/USD";

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

        CURLcode res = curl_easy_perform(curl);
        curl_easy_cleanup(curl);

        if (res != CURLE_OK) {
            cerr << "Failed to fetch exchange rate: " << curl_easy_strerror(res) << endl;
            return -1.0;
        }

        try {
            json j = json::parse(readBuffer);
            if (j.contains("rates") && j["rates"].contains("INR")) {
                return j["rates"]["INR"].get<double>();
            }
            return -1.0;
        } catch (exception& e) {
            cerr << "Failed to parse exchange rate: " << e.what() << endl;
            return -1.0;
        }
    }
};

// Configuration class
class Config {
public:
    string pushcut_secret;
    string pushcut_notification_name;
    double usd_to_inr_rate;
    bool auto_update_currency;

    Config() : usd_to_inr_rate(83.0), auto_update_currency(true) {} // Default rate

    bool load(const string& filename);
    void save(const string& filename);
};

// Holding structure
struct Holding {
    int id;
    string ticker;
    string type; // "crypto" or "stock"
    double quantity;
    double avg_buy_price;
    double alert_price;
    string currency; // "USD" or "INR"
};

// Database Manager
class DatabaseManager {
private:
    sqlite3* db;
    string db_path;

public:
    DatabaseManager(const string& path) : db(nullptr), db_path(path) {}

    ~DatabaseManager() {
        if (db) sqlite3_close(db);
    }

    bool initialize() {
        int rc = sqlite3_open(db_path.c_str(), &db);
        if (rc) {
            cerr << "Can't open database: " << sqlite3_errmsg(db) << endl;
            return false;
        }

        const char* sql =
            "CREATE TABLE IF NOT EXISTS holdings ("
            "id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "ticker TEXT NOT NULL,"
            "type TEXT NOT NULL," // crypto or stock
            "quantity REAL NOT NULL,"
            "avg_buy_price REAL NOT NULL,"
            "alert_price REAL,"
            "currency TEXT NOT NULL" // USD or INR
            ");";

        char* errMsg;
        rc = sqlite3_exec(db, sql, nullptr, nullptr, &errMsg);
        if (rc != SQLITE_OK) {
            cerr << "SQL error: " << errMsg << endl;
            sqlite3_free(errMsg);
            return false;
        }

        return true;
    }

    bool addHolding(const Holding& h) {
        const char* sql = "INSERT INTO holdings (ticker, type, quantity, avg_buy_price, alert_price, currency) "
                         "VALUES (?, ?, ?, ?, ?, ?);";
        sqlite3_stmt* stmt;

        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            cerr << "Failed to prepare statement: " << sqlite3_errmsg(db) << endl;
            return false;
        }

        sqlite3_bind_text(stmt, 1, h.ticker.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, h.type.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(stmt, 3, h.quantity);
        sqlite3_bind_double(stmt, 4, h.avg_buy_price);
        sqlite3_bind_double(stmt, 5, h.alert_price);
        sqlite3_bind_text(stmt, 6, h.currency.c_str(), -1, SQLITE_TRANSIENT);

        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        return rc == SQLITE_DONE;
    }

    bool removeHolding(int id) {
        const char* sql = "DELETE FROM holdings WHERE id = ?;";
        sqlite3_stmt* stmt;

        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            return false;
        }

        sqlite3_bind_int(stmt, 1, id);
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        return rc == SQLITE_DONE;
    }

    vector<Holding> getAllHoldings() {
        vector<Holding> holdings;
        const char* sql = "SELECT id, ticker, type, quantity, avg_buy_price, alert_price, currency FROM holdings;";
        sqlite3_stmt* stmt;

        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            return holdings;
        }

        while (sqlite3_step(stmt) == SQLITE_ROW) {
            Holding h;
            h.id = sqlite3_column_int(stmt, 0);
            h.ticker = (const char*)sqlite3_column_text(stmt, 1);
            h.type = (const char*)sqlite3_column_text(stmt, 2);
            h.quantity = sqlite3_column_double(stmt, 3);
            h.avg_buy_price = sqlite3_column_double(stmt, 4);
            h.alert_price = sqlite3_column_double(stmt, 5);
            h.currency = (const char*)sqlite3_column_text(stmt, 6);
            holdings.push_back(h);
        }

        sqlite3_finalize(stmt);
        return holdings;
    }

    bool updateAlertPrice(int id, double price) {
        const char* sql = "UPDATE holdings SET alert_price = ? WHERE id = ?;";
        sqlite3_stmt* stmt;

        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            return false;
        }

        sqlite3_bind_double(stmt, 1, price);
        sqlite3_bind_int(stmt, 2, id);
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        return rc == SQLITE_DONE;
    }
};

// Price Fetcher
class PriceFetcher {
private:
    // Convert common crypto symbols to CoinGecko IDs
    string symbolToCoingeckoId(string symbol) {
        // Convert to lowercase
        for (auto& c : symbol) c = tolower(c);

        // Common mappings
        map<string, string> symbolMap = {
            {"btc", "bitcoin"},
            {"eth", "ethereum"},
            {"usdt", "tether"},
            {"bnb", "binancecoin"},
            {"sol", "solana"},
            {"xrp", "ripple"},
            {"usdc", "usd-coin"},
            {"ada", "cardano"},
            {"doge", "dogecoin"},
            {"trx", "tron"},
            {"avax", "avalanche-2"},
            {"shib", "shiba-inu"},
            {"dot", "polkadot"},
            {"matic", "matic-network"},
            {"link", "chainlink"},
            {"dai", "dai"},
            {"ltc", "litecoin"},
            {"bch", "bitcoin-cash"},
            {"uni", "uniswap"},
            {"atom", "cosmos"}
        };

        if (symbolMap.find(symbol) != symbolMap.end()) {
            return symbolMap[symbol];
        }

        // If not in map, assume it's already a CoinGecko ID
        return symbol;
    }

public:
    // Fetch crypto price from CoinGecko (returns USD price)
    double fetchCryptoPrice(const string& ticker) {
        CURL* curl = curl_easy_init();
        if (!curl) return -1.0;

        // Convert symbol to CoinGecko ID
        string coinId = symbolToCoingeckoId(ticker);

        string readBuffer;
        string url = "https://api.coingecko.com/api/v3/simple/price?ids=" +
                     coinId + "&vs_currencies=usd";

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

        CURLcode res = curl_easy_perform(curl);
        curl_easy_cleanup(curl);

        if (res != CURLE_OK) {
            cerr << "Failed to fetch crypto price: " << curl_easy_strerror(res) << endl;
            return -1.0;
        }

        try {
            json j = json::parse(readBuffer);

            // Check if the coin ID exists in response
            if (j.contains(coinId) && j[coinId].contains("usd")) {
                return j[coinId]["usd"].get<double>();
            } else {
                cerr << "Crypto '" << ticker << "' (ID: " << coinId << ") not found. ";
                cerr << "Use CoinGecko ID (e.g., 'bitcoin', 'ethereum') or common symbols (BTC, ETH)." << endl;
                return -1.0;
            }
        } catch (exception& e) {
            cerr << "Failed to parse crypto price: " << e.what() << endl;
            return -1.0;
        }
    }

    // Fetch stock price from Yahoo Finance (returns price in stock's native currency)
    double fetchStockPrice(const string& ticker) {
        CURL* curl = curl_easy_init();
        if (!curl) return -1.0;

        string readBuffer;
        // Using Yahoo Finance API v8
        string url = "https://query1.finance.yahoo.com/v8/finance/chart/" + ticker;

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0");

        CURLcode res = curl_easy_perform(curl);
        curl_easy_cleanup(curl);

        if (res != CURLE_OK) {
            cerr << "Failed to fetch stock price: " << curl_easy_strerror(res) << endl;
            return -1.0;
        }

        try {
            json j = json::parse(readBuffer);
            return j["chart"]["result"][0]["meta"]["regularMarketPrice"].get<double>();
        } catch (exception& e) {
            cerr << "Failed to parse stock price: " << e.what() << endl;
            return -1.0;
        }
    }
};

// Alert Manager
class AlertManager {
private:
    string pushcut_secret;
    string notification_name;

public:
    AlertManager(const string& secret, const string& name)
        : pushcut_secret(secret), notification_name(name) {}

    bool sendAlert(const string& ticker, double current_price, double alert_price, const string& direction) {
        if (pushcut_secret.empty()) {
            cout << "⚠️  ALERT: " << ticker << " hit " << direction << " alert! "
                 << "Current: $" << current_price << ", Alert: $" << alert_price << endl;
            return true;
        }

        CURL* curl = curl_easy_init();
        if (!curl) return false;

        // URL encode the notification name
        char* encoded_name = curl_easy_escape(curl, notification_name.c_str(), notification_name.length());
        if (!encoded_name) {
            curl_easy_cleanup(curl);
            return false;
        }

        // Use webhook format: https://api.pushcut.io/{key}/notifications/{name}
        string url = "https://api.pushcut.io/" + pushcut_secret + "/notifications/" + string(encoded_name);
        curl_free(encoded_name);

        json payload;
        payload["text"] = ticker + " Alert!";
        payload["title"] = ticker + " hit " + direction + " $" + to_string(alert_price);
        payload["input"] = "Current price: $" + to_string(current_price);

        string jsonStr = payload.dump();
        string readBuffer;

        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, "Content-Type: application/json");

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, jsonStr.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

        CURLcode res = curl_easy_perform(curl);

        if (res == CURLE_OK) {
            cout << "✓ Alert sent to PushCut!" << endl;
        } else {
            cout << "✗ Failed to send alert: " << curl_easy_strerror(res) << endl;
            if (!readBuffer.empty()) {
                cout << "Response: " << readBuffer << endl;
            }
        }

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        return res == CURLE_OK;
    }
};

// Portfolio Manager
class PortfolioManager {
private:
    DatabaseManager& db;
    PriceFetcher fetcher;
    AlertManager& alertMgr;
    double usd_to_inr;

public:
    PortfolioManager(DatabaseManager& database, AlertManager& alert, double usd_inr)
        : db(database), alertMgr(alert), usd_to_inr(usd_inr) {}

    void displayPortfolio() {
        auto holdings = db.getAllHoldings();

        if (holdings.empty()) {
            cout << "No holdings in portfolio." << endl;
            return;
        }

        cout << "\n╔════════════════════════════════════════════════════════════════════════════════╗" << endl;
        cout << "║                           PORTFOLIO TRACKER                                    ║" << endl;
        cout << "╠════════════════════════════════════════════════════════════════════════════════╣" << endl;

        double total_value_usd = 0.0;
        double total_invested_usd = 0.0;

        cout << left << setw(4) << "ID"
             << setw(12) << "Ticker"
             << setw(8) << "Type"
             << setw(12) << "Quantity"
             << setw(14) << "Avg Buy"
             << setw(14) << "Current"
             << setw(14) << "Value"
             << setw(12) << "PnL %" << endl;
        cout << string(90, '-') << endl;

        for (const auto& h : holdings) {
            double current_price = -1.0;

            if (h.type == "crypto") {
                current_price = fetcher.fetchCryptoPrice(h.ticker);
            } else {
                current_price = fetcher.fetchStockPrice(h.ticker);
            }

            if (current_price < 0) {
                cout << "Failed to fetch price for " << h.ticker << endl;
                continue;
            }

            // Convert to USD if needed
            double current_price_usd = (h.currency == "INR") ? current_price / usd_to_inr : current_price;
            double avg_buy_usd = (h.currency == "INR") ? h.avg_buy_price / usd_to_inr : h.avg_buy_price;

            double value = h.quantity * current_price_usd;
            double invested = h.quantity * avg_buy_usd;
            double pnl_percent = ((current_price_usd - avg_buy_usd) / avg_buy_usd) * 100.0;

            total_value_usd += value;
            total_invested_usd += invested;

            cout << left << setw(4) << h.id
                 << setw(12) << h.ticker
                 << setw(8) << h.type
                 << setw(12) << fixed << setprecision(4) << h.quantity
                 << "$" << setw(13) << setprecision(2) << avg_buy_usd
                 << "$" << setw(13) << setprecision(2) << current_price_usd
                 << "$" << setw(13) << setprecision(2) << value
                 << (pnl_percent >= 0 ? "+" : "") << setprecision(2) << pnl_percent << "%" << endl;

            // Check alerts
            if (h.alert_price > 0) {
                double alert_price_usd = (h.currency == "INR") ? h.alert_price / usd_to_inr : h.alert_price;
                if (current_price_usd >= alert_price_usd) {
                    alertMgr.sendAlert(h.ticker, current_price_usd, alert_price_usd, "target");
                }
            }
        }

        double total_pnl_usd = total_value_usd - total_invested_usd;
        double total_pnl_percent = (total_pnl_usd / total_invested_usd) * 100.0;

        cout << string(90, '=') << endl;
        cout << "TOTAL VALUE (USD): $" << fixed << setprecision(2) << total_value_usd
             << " | (INR): ₹" << (total_value_usd * usd_to_inr) << endl;
        cout << "TOTAL INVESTED (USD): $" << total_invested_usd
             << " | (INR): ₹" << (total_invested_usd * usd_to_inr) << endl;
        cout << "TOTAL PnL (USD): $" << total_pnl_usd
             << " | (INR): ₹" << (total_pnl_usd * usd_to_inr)
             << " (" << (total_pnl_percent >= 0 ? "+" : "") << total_pnl_percent << "%)" << endl;
        cout << "╚════════════════════════════════════════════════════════════════════════════════╝\n" << endl;
    }

    void checkAlerts() {
        auto holdings = db.getAllHoldings();

        for (const auto& h : holdings) {
            if (h.alert_price <= 0) continue;

            double current_price = -1.0;

            if (h.type == "crypto") {
                current_price = fetcher.fetchCryptoPrice(h.ticker);
            } else {
                current_price = fetcher.fetchStockPrice(h.ticker);
            }

            if (current_price < 0) continue;

            // Convert to USD for comparison
            double current_price_usd = (h.currency == "INR") ? current_price / usd_to_inr : current_price;
            double alert_price_usd = (h.currency == "INR") ? h.alert_price / usd_to_inr : h.alert_price;

            if (current_price_usd >= alert_price_usd) {
                alertMgr.sendAlert(h.ticker, current_price_usd, alert_price_usd, "target");
            }
        }
    }
};

// Config implementation
bool Config::load(const string& filename) {
    ifstream file(filename);
    if (!file.is_open()) return false;

    try {
        json j;
        file >> j;

        if (j.contains("pushcut_secret")) pushcut_secret = j["pushcut_secret"];
        if (j.contains("pushcut_notification_name")) pushcut_notification_name = j["pushcut_notification_name"];
        if (j.contains("usd_to_inr_rate")) usd_to_inr_rate = j["usd_to_inr_rate"];
        if (j.contains("auto_update_currency")) auto_update_currency = j["auto_update_currency"];

        return true;
    } catch (exception& e) {
        cerr << "Failed to load config: " << e.what() << endl;
        return false;
    }
}

void Config::save(const string& filename) {
    json j;
    j["pushcut_secret"] = pushcut_secret;
    j["pushcut_notification_name"] = pushcut_notification_name;
    j["usd_to_inr_rate"] = usd_to_inr_rate;
    j["auto_update_currency"] = auto_update_currency;

    ofstream file(filename);
    file << j.dump(4);
}

// Main CLI
void printHelp() {
    cout << "\n╔════════════════════════════════════════════════════════════════╗" << endl;
    cout << "║          Portfolio Alerts and Manager - Commands              ║" << endl;
    cout << "╠════════════════════════════════════════════════════════════════╣" << endl;
    cout << "║ add <type> <ticker> <qty> <avg_price> <currency> [alert]      ║" << endl;
    cout << "║   - Add holding (type: crypto/stock, currency: USD/INR)       ║" << endl;
    cout << "║ remove <id>       - Remove holding by ID                      ║" << endl;
    cout << "║ list              - Display portfolio with live prices        ║" << endl;
    cout << "║ alert <id> <price> - Set alert price for holding             ║" << endl;
    cout << "║ check             - Check all price alerts                    ║" << endl;
    cout << "║ config            - Show/update configuration                 ║" << endl;
    cout << "║ help              - Show this help                            ║" << endl;
    cout << "║ exit              - Exit the program                          ║" << endl;
    cout << "╚════════════════════════════════════════════════════════════════╝\n" << endl;
}

int main(int argc, char* argv[]) {
    // Initialize
    Config config;
    config.load("config.json");

    // Auto-update currency rate if enabled
    if (config.auto_update_currency) {
        cout << "Fetching live USD to INR exchange rate..." << endl;
        CurrencyConverter converter;
        double live_rate = converter.fetchUSDtoINR();

        if (live_rate > 0) {
            config.usd_to_inr_rate = live_rate;
            config.save("config.json");
            cout << "✓ Updated USD to INR rate: " << fixed << setprecision(2) << live_rate << endl;
        } else {
            cout << "⚠️  Failed to fetch live rate, using saved rate: " << config.usd_to_inr_rate << endl;
        }
    }

    DatabaseManager db("portfolio.db");
    if (!db.initialize()) {
        cerr << "Failed to initialize database!" << endl;
        return 1;
    }

    AlertManager alertMgr(config.pushcut_secret, config.pushcut_notification_name);
    PortfolioManager portfolio(db, alertMgr, config.usd_to_inr_rate);

    cout << "╔═══════════════════════════════════════════════════════════════╗" << endl;
    cout << "║      Portfolio Alerts and Manager (C++ / SQLite / PushCut)   ║" << endl;
    cout << "╚═══════════════════════════════════════════════════════════════╝" << endl;

    printHelp();

    string command;
    while (true) {
        cout << "\n> ";
        if (!getline(cin, command)) break;

        istringstream iss(command);
        string cmd;
        iss >> cmd;

        if (cmd == "exit" || cmd == "quit") {
            break;
        }
        else if (cmd == "help") {
            printHelp();
        }
        else if (cmd == "add") {
            string type, ticker, currency;
            double quantity, avg_price, alert_price = 0;

            iss >> type >> ticker >> quantity >> avg_price >> currency;
            if (iss >> alert_price) {}

            Holding h;
            h.type = type;
            h.ticker = ticker;
            h.quantity = quantity;
            h.avg_buy_price = avg_price;
            h.currency = currency;
            h.alert_price = alert_price;

            if (db.addHolding(h)) {
                cout << "✓ Added " << ticker << " to portfolio" << endl;
            } else {
                cout << "✗ Failed to add holding" << endl;
            }
        }
        else if (cmd == "remove") {
            int id;
            iss >> id;

            if (db.removeHolding(id)) {
                cout << "✓ Removed holding #" << id << endl;
            } else {
                cout << "✗ Failed to remove holding" << endl;
            }
        }
        else if (cmd == "list") {
            portfolio.displayPortfolio();
        }
        else if (cmd == "alert") {
            int id;
            double price;
            iss >> id >> price;

            if (db.updateAlertPrice(id, price)) {
                cout << "✓ Alert set for holding #" << id << " at $" << price << endl;
            } else {
                cout << "✗ Failed to set alert" << endl;
            }
        }
        else if (cmd == "check") {
            cout << "Checking alerts..." << endl;
            portfolio.checkAlerts();
            cout << "Alert check complete." << endl;
        }
        else if (cmd == "config") {
            cout << "\nCurrent Configuration:" << endl;
            cout << "  PushCut Secret: " << (config.pushcut_secret.empty() ? "(not set)" : "********") << endl;
            cout << "  Notification Name: " << config.pushcut_notification_name << endl;
            cout << "  USD to INR Rate: " << config.usd_to_inr_rate << endl;

            cout << "\nUpdate? (y/n): ";
            string response;
            getline(cin, response);

            if (response == "y") {
                cout << "PushCut Secret: ";
                getline(cin, config.pushcut_secret);
                cout << "Notification Name: ";
                getline(cin, config.pushcut_notification_name);
                cout << "USD to INR Rate: ";
                cin >> config.usd_to_inr_rate;
                cin.ignore();

                config.save("config.json");
                cout << "✓ Configuration saved" << endl;
            }
        }
        else if (!cmd.empty()) {
            cout << "Unknown command. Type 'help' for available commands." << endl;
        }
    }

    cout << "\nGoodbye!" << endl;
    return 0;
}
