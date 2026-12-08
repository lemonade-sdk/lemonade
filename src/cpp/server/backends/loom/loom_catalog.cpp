#include "lemon/backends/loom/loom_catalog.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

namespace fs = std::filesystem;

namespace lemon {
namespace backends {
namespace loom {

namespace {

constexpr int kCacheSchema = 5;
constexpr std::size_t kMaxListingPages = 20;

enum class Fetch { Found, Missing, Failed };

struct Settled {
    bool done = false;
    std::optional<ListedBundle> bundle;
};

struct ListingItem {
    std::string repo_id;
    std::string sha;
};

std::string mode_name(BundleMode mode) {
    switch (mode) {
        case BundleMode::Chat: return "chat";
        case BundleMode::Image: return "image";
        default: return "unsupported";
    }
}

BundleMode mode_from_name(const std::string& name) {
    if (name == "chat") return BundleMode::Chat;
    if (name == "image") return BundleMode::Image;
    return BundleMode::Unsupported;
}

json to_json(const ListedBundle& bundle) {
    json value = {{"repo_id", bundle.repo_id},
                  {"name", bundle.name},
                  {"labels", bundle.labels},
                  {"mode", mode_name(bundle.mode)},
                  {"size_gb", bundle.size_gb},
                  {"targets", bundle.targets},
                  {"edit_targets", bundle.edit_targets}};
    if (bundle.targets_unverified) value["targets_unverified"] = true;
    return value;
}

std::optional<ListedBundle> bundle_from_json(const json& value, bool legacy) {
    try {
        ListedBundle bundle;
        bundle.repo_id = value.at("repo_id").get<std::string>();
        bundle.name = value.at("name").get<std::string>();
        bundle.labels = value.at("labels").get<std::vector<std::string>>();
        bundle.mode = mode_from_name(value.at("mode").get<std::string>());
        bundle.size_gb = value.at("size_gb").get<double>();
        if (bundle.mode == BundleMode::Unsupported) return std::nullopt;
        bundle.targets_unverified = legacy || value.value("targets_unverified", false);
        if (!bundle.targets_unverified) {
            bundle.targets = value.at("targets").get<std::set<std::string>>();
            if (bundle.targets.empty()) return std::nullopt;
            if (value.contains("edit_targets")) {
                bundle.edit_targets = value.at("edit_targets").get<std::set<std::string>>();
            }
        }
        return bundle;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::string next_page(const TextResponse& response) {
    const auto link = response.headers.find("link");
    if (link == response.headers.end()) return "";
    std::stringstream parts(link->second);
    std::string part;
    while (std::getline(parts, part, ',')) {
        if (part.find("rel=\"next\"") == std::string::npos) continue;
        const std::size_t open = part.find('<');
        const std::size_t close = part.find('>', open == std::string::npos ? 0 : open);
        if (open != std::string::npos && close != std::string::npos && close > open + 1) {
            return part.substr(open + 1, close - open - 1);
        }
    }
    return "";
}

std::string origin_of(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return "";
    const std::size_t path = url.find('/', scheme + 3);
    return url.substr(0, path);
}

std::optional<std::vector<ListingItem>> list_repositories(const CatalogTransport& transport,
                                                        std::atomic<bool>* stop) {
    std::vector<ListingItem> items;
    std::set<std::string> seen;
    std::string url = transport.list_url;
    const std::string origin = origin_of(url);
    for (std::size_t page = 0; !url.empty() && page < kMaxListingPages; ++page) {
        const TextResponse response = transport.get(url, stop);
        if (response.status != 200) return std::nullopt;
        const json listing = json::parse(response.body, nullptr, false);
        if (!listing.is_array()) return std::nullopt;
        for (const auto& entry : listing) {
            if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string() ||
                !entry.contains("sha") || !entry["sha"].is_string()) {
                continue;
            }
            std::vector<std::string> tags;
            if (entry.contains("tags") && entry["tags"].is_array()) {
                for (const auto& tag : entry["tags"]) {
                    if (tag.is_string()) tags.push_back(tag.get<std::string>());
                }
            }
            if (!is_listable_repository(tags)) continue;
            const std::string id = entry["id"].get<std::string>();
            if (seen.insert(id).second) items.push_back({id, entry["sha"].get<std::string>()});
        }
        url = next_page(response);
        if (!url.empty() && origin_of(url) != origin) return std::nullopt;
    }
    if (!url.empty()) return std::nullopt;
    return items;
}

Fetch get_json(const CatalogTransport& transport, const std::string& url, std::atomic<bool>* stop,
               json& out) {
    const TextResponse response = transport.get(url, stop);
    if (response.status == 404) return Fetch::Missing;
    if (response.status != 200) return Fetch::Failed;
    out = json::parse(response.body, nullptr, false);
    return out.is_discarded() ? Fetch::Failed : Fetch::Found;
}

std::optional<std::vector<std::string>> sdk_tags(const CatalogTransport& transport,
                                                const std::string& repo_id,
                                                std::atomic<bool>* stop) {
    if (!transport.refs_url) return std::vector<std::string>{};
    json refs;
    const Fetch state = get_json(transport, transport.refs_url(repo_id), stop, refs);
    if (state == Fetch::Missing) return std::vector<std::string>{};
    if (state != Fetch::Found || !refs.is_object() ||
        !refs.contains("tags") || !refs["tags"].is_array()) {
        return std::nullopt;
    }
    for (const auto& tag : refs["tags"]) {
        if (!tag.is_object() || !tag.contains("name") || !tag["name"].is_string() ||
            tag["name"].get_ref<const std::string&>().empty()) {
            return std::nullopt;
        }
    }
    return sdk_tags_newest_first(refs);
}

Settled fetch_bundle(const CatalogTransport& transport, const std::string& repo_id,
                     const std::string& sha, std::atomic<bool>* stop) {
    const auto read = [&](const std::string& revision, const char* path, json& out) {
        return get_json(transport, transport.file_url(repo_id, revision, path), stop, out);
    };

    std::string revision = sha;
    json card;
    Fetch state = read(revision, kCardFile, card);
    if (state == Fetch::Failed) return {};
    if (state == Fetch::Found && !supports_card(card)) {
        const auto tags = sdk_tags(transport, repo_id, stop);
        if (!tags) return {};
        state = Fetch::Missing;
        for (const auto& tag : *tags) {
            json tagged;
            const Fetch tag_state = read(tag, kCardFile, tagged);
            if (tag_state == Fetch::Failed) return {};
            if (tag_state == Fetch::Found && supports_card(tagged)) {
                revision = tag;
                card = std::move(tagged);
                state = Fetch::Found;
                break;
            }
        }
    }
    if (state == Fetch::Missing) return {true, std::nullopt};

    json lock;
    state = read(revision, kLockFile, lock);
    if (state == Fetch::Failed) return {};
    if (state == Fetch::Missing) return {true, std::nullopt};

    json info = json::object();
    state = read(revision, kInfoFile, info);
    if (state == Fetch::Failed) return {};
    if (state == Fetch::Missing) info = json::object();

    return {true, listed_bundle(repo_id, card, lock, info)};
}

}  // namespace

std::string organization_list_url(const std::string& endpoint, const std::string& organization) {
    return endpoint + "/api/models?author=" + organization +
           "&filter=loom-serve&limit=1000&expand%5B%5D=sha&expand%5B%5D=tags";
}

BundleCatalog::BundleCatalog(fs::path cache_file, CatalogOptions options)
    : cache_file_(std::move(cache_file)), options_(options) {}

void BundleCatalog::load_locked() {
    if (loaded_) return;
    loaded_ = true;
    if (cache_file_.empty()) return;
    try {
        std::ifstream stream(cache_file_, std::ios::binary);
        if (!stream) return;
        const json document = json::parse(stream, nullptr, false);
        if (!document.is_object() || !document.contains("repos") || !document["repos"].is_object()) {
            return;
        }
        const int schema = document.value("schema", 0);
        const bool legacy = schema == 3;
        if (!legacy && schema != kCacheSchema) return;
        for (const auto& [repo_id, value] : document["repos"].items()) {
            if (!value.is_object() || !value.contains("sha") || !value["sha"].is_string()) continue;
            Entry entry;
            entry.sha = value["sha"].get<std::string>();
            if (value.contains("bundle") && value["bundle"].is_object()) {
                entry.bundle = bundle_from_json(value["bundle"], legacy);
                if (!entry.bundle || entry.bundle->repo_id != repo_id) continue;
            } else if (legacy) {
                // Schema 3 could settle failed /refs lookups as missing bundles.
                continue;
            }
            entries_[repo_id] = std::move(entry);
        }
    } catch (const std::exception& error) {
        LOG(WARNING, "Loom") << "Ignoring the unreadable bundle catalog cache: " << error.what()
                             << std::endl;
        entries_.clear();
    }
}

bool BundleCatalog::save_locked() const {
    if (cache_file_.empty()) return true;
    json repos = json::object();
    for (const auto& [repo_id, entry] : entries_) {
        repos[repo_id] = {{"sha", entry.sha},
                          {"bundle", entry.bundle ? to_json(*entry.bundle) : json(nullptr)}};
    }
    const json document = {{"schema", kCacheSchema}, {"repos", repos}};
    std::error_code ec;
    fs::create_directories(cache_file_.parent_path(), ec);
    const fs::path staged = fs::path(cache_file_).concat(".tmp");
    std::ofstream stream(staged, std::ios::binary | std::ios::trunc);
    if (!stream) return false;
    stream << document.dump();
    stream.close();
    if (!stream) {
        fs::remove(staged, ec);
        return false;
    }
    fs::rename(staged, cache_file_, ec);
    if (!ec) return true;
    fs::remove(staged, ec);
    return false;
}

std::vector<ListedBundle> BundleCatalog::snapshot_locked() const {
    std::vector<ListedBundle> bundles;
    for (const auto& [repo_id, entry] : entries_) {
        (void)repo_id;
        if (entry.bundle) bundles.push_back(*entry.bundle);
    }
    return bundles;
}

std::string BundleCatalog::fingerprint_locked() const {
    json bundles = json::array();
    for (const auto& bundle : snapshot_locked()) bundles.push_back(to_json(bundle));
    return bundles.dump();
}

std::vector<ListedBundle> BundleCatalog::cached() {
    std::lock_guard<std::mutex> lock(mutex_);
    load_locked();
    return snapshot_locked();
}

std::vector<ListedBundle> BundleCatalog::refresh(const CatalogTransport& transport) {
    std::lock_guard<std::mutex> refreshing(refresh_mutex_);

    std::map<std::string, std::string> known;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load_locked();
        const auto now = std::chrono::steady_clock::now();
        if (now < fresh_until_ || now < retry_at_) return snapshot_locked();
        for (const auto& [repo_id, entry] : entries_) {
            if (!entry.bundle || !entry.bundle->targets_unverified) known[repo_id] = entry.sha;
        }
    }

    const auto started = std::chrono::steady_clock::now();
    std::optional<std::vector<ListingItem>> listing;
    try {
        listing = list_repositories(transport, &stopping_);
    } catch (const std::exception& error) {
        LOG(WARNING, "Loom") << "Cannot list the " << kBundleOrganization
                             << " bundles: " << error.what() << std::endl;
    }
    if (!listing) {
        std::lock_guard<std::mutex> lock(mutex_);
        retry_at_ = std::chrono::steady_clock::now() + options_.retry_after;
        LOG(WARNING, "Loom") << "Cannot list the " << kBundleOrganization
                             << " bundles; using the catalog cached on disk" << std::endl;
        return snapshot_locked();
    }

    std::set<std::string> current;
    std::vector<ListingItem> pending;
    for (const auto& item : *listing) {
        current.insert(item.repo_id);
        const auto seen = known.find(item.repo_id);
        if (seen == known.end() || seen->second != item.sha) pending.push_back(item);
    }

    std::vector<Settled> settled(pending.size());
    std::atomic<std::size_t> next{0};
    const auto give_up = started + options_.deadline;
    const auto work = [&] {
        for (std::size_t index = next++; index < pending.size(); index = next++) {
            if (stopping_ || std::chrono::steady_clock::now() > give_up) return;
            try {
                settled[index] =
                    fetch_bundle(transport, pending[index].repo_id, pending[index].sha, &stopping_);
            } catch (const std::exception& error) {
                LOG(WARNING, "Loom") << "Cannot read " << pending[index].repo_id << ": "
                                     << error.what() << std::endl;
            }
        }
    };
    {
        std::vector<std::thread> workers;
        struct JoinWorkers {
            std::vector<std::thread>& workers;
            ~JoinWorkers() {
                for (auto& worker : workers) worker.join();
            }
        } join_workers{workers};
        const int worker_count =
            std::max(1, std::min<int>(options_.workers, static_cast<int>(pending.size())));
        for (int i = 0; i < worker_count && !pending.empty(); ++i) workers.emplace_back(work);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t unsettled = 0;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        if (!settled[i].done) {
            ++unsettled;
            continue;
        }
        entries_[pending[i].repo_id] = Entry{pending[i].sha, std::move(settled[i].bundle)};
    }
    bool pruned = false;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (current.count(it->first) == 0) {
            it = entries_.erase(it);
            pruned = true;
        } else {
            ++it;
        }
    }
    if (!pending.empty() || pruned || unsaved_) unsaved_ = !save_locked();

    const auto finished = std::chrono::steady_clock::now();
    if (unsettled > 0) {
        retry_at_ = finished + options_.retry_after;
        LOG(WARNING, "Loom") << unsettled << " of " << listing->size()
                             << " bundle repositories could not be read; they are retried later"
                             << std::endl;
    } else {
        fresh_until_ = finished + options_.ttl;
    }
    LOG(INFO, "Loom") << "Bundle catalog: " << snapshot_locked().size() << " of " << listing->size()
                      << " " << kBundleOrganization << " repositories are listable ("
                      << pending.size() - unsettled << " refreshed)" << std::endl;
    return snapshot_locked();
}

void BundleCatalog::run_background(CatalogTransport transport) {
    std::string before;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        before = fingerprint_locked();
    }
    try {
        refresh(transport);
    } catch (const std::exception& error) {
        LOG(WARNING, "Loom") << "Bundle catalog refresh failed: " << error.what() << std::endl;
        std::lock_guard<std::mutex> lock(mutex_);
        retry_at_ = std::chrono::steady_clock::now() + options_.retry_after;
    }
    Notify notify;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = fingerprint_locked() != before;
        accepting_notifications_ = false;
        notify = std::move(pending_notify_);
    }
    if (changed && notify && !stopping_) {
        try {
            notify();
        } catch (const std::exception& error) {
            LOG(WARNING, "Loom") << "Cannot announce the refreshed bundle catalog: "
                                 << error.what() << std::endl;
        }
    }
}

bool BundleCatalog::worker_busy_locked() const {
    return worker_.joinable() &&
           worker_done_.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
}

bool BundleCatalog::refresh_due_locked() const {
    const auto now = std::chrono::steady_clock::now();
    return !stopping_ && now >= fresh_until_ && now >= retry_at_;
}

bool BundleCatalog::refresh_due() {
    std::lock_guard<std::mutex> lock(mutex_);
    return refresh_due_locked() && !worker_busy_locked();
}

std::vector<ListedBundle> BundleCatalog::poll(const CatalogTransport& transport, Notify on_change) {
    std::thread finished;
    std::vector<ListedBundle> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load_locked();
        snapshot = snapshot_locked();
        if (stopping_) return snapshot;
        if (worker_busy_locked()) {
            if (accepting_notifications_ && !pending_notify_) pending_notify_ = std::move(on_change);
            return snapshot;
        }
        if (!refresh_due_locked()) return snapshot;

        std::packaged_task<void()> task([this, transport]() mutable {
            run_background(std::move(transport));
        });
        auto done = task.get_future().share();
        std::thread next([task = std::move(task)]() mutable { task.make_ready_at_thread_exit(); });
        finished = std::move(worker_);
        worker_ = std::move(next);
        worker_done_ = std::move(done);
        pending_notify_ = std::move(on_change);
        accepting_notifications_ = true;
    }
    if (finished.joinable()) finished.join();
    return snapshot;
}

void BundleCatalog::wait_idle() {
    std::shared_future<void> done;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!worker_.joinable() || worker_.get_id() == std::this_thread::get_id()) return;
        done = worker_done_;
    }
    done.wait();
    std::thread finished;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!worker_busy_locked()) finished = std::move(worker_);
    }
    if (finished.joinable()) finished.join();
}

void BundleCatalog::quiesce() {
    stopping_ = true;
    wait_idle();
    stopping_ = false;
}

BundleCatalog::~BundleCatalog() {
    stopping_ = true;
    wait_idle();
}

}  // namespace loom
}  // namespace backends
}  // namespace lemon
