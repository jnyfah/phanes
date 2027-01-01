module;
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <system_error>
#include <thread>
#include <vector>

module scanner;

import :scheduler;

struct Scanner
{
    auto scan(const std::filesystem::path& root, std::size_t num_threads) -> DirectoryTree;

  private:
    void scan_directory(DirectoryId id);

    DirectoryTree tree;
    std::shared_mutex dir_mutex; // shared for reads/per-node writes, exclusive for push_back
    std::mutex guard; // exclusive for tree.files and tree.errors
    std::mutex arena_mutex;
    std::atomic_int active_tasks{0}; // counter of how many directory scans are currently in flight
    std::atomic<DirectoryId> next_dir_id{0};
    std::atomic<FileId> next_file_id{0};
    std::function<void(DirectoryId)> submit_task;
};

void Scanner::scan_directory(DirectoryId id)
{
    const std::filesystem::path dirPath = [&]
    {
        std::shared_lock lock(dir_mutex);
        return tree.directories[id].path;
    }();

    // this variables are local to each thread
    thread_local std::vector<DirectoryNode> local_dirs;
    thread_local std::vector<FileNode> local_files;
    thread_local std::vector<ErrorRecord> local_errors;
    thread_local std::vector<NameChar> local_arena;

    local_dirs.clear();
    local_files.clear();
    local_errors.clear();
    local_arena.clear();

    std::error_code type_ec, size_ec, time_ec, itr_ec;

    for (std::filesystem::directory_iterator it(dirPath,
                                                std::filesystem::directory_options::skip_permission_denied,
                                                itr_ec);
         it != std::filesystem::directory_iterator();
         it.increment(itr_ec))
    {
        if (itr_ec && itr_ec != std::errc::permission_denied)
        {
            local_errors.push_back({dirPath, ErrorKind::NotFound, NodeKind::Directory});
            continue;
        }

        itr_ec.clear();
        const auto& entry = *it;

        auto status = entry.symlink_status(type_ec);
        if (type_ec)
        {
            local_errors.push_back({entry.path(), ErrorKind::FileError, NodeKind::File});
            continue;
        }

        switch (status.type())
        {
        case std::filesystem::file_type::directory:
        {
            DirectoryNode directory{};
            directory.parent = id;
            directory.path = entry.path();
            local_dirs.push_back(std::move(directory));
            break;
        }
        case std::filesystem::file_type::regular:
        case std::filesystem::file_type::symlink:
        {
            // native() is already in NameChar's encoding (wchar_t on Windows, char on
            // POSIX), so this is a plain copy into the arena, no conversion needed.
            auto getRef = [&](std::string_view name)
            {
                NameRef ref{static_cast<std::uint32_t>(local_arena.size()), static_cast<std::uint32_t>(name.size())};
                local_arena.insert(local_arena.end(), name.begin(), name.end());
                return ref;
            };

            const bool is_symlink = status.type() == std::filesystem::file_type::symlink;

            const auto& native = entry.path().native();
            auto pos = native.find_last_of("/\\");
            std::string_view name = (pos == std::string::npos) ? native : std::string_view(native).substr(pos + 1);

            FileNode file{};
            file.parent = id;
            file.name = getRef(name);
            file.is_symlink = is_symlink;

            if (!is_symlink)
            {
                auto size = entry.file_size(size_ec);
                if (!size_ec)
                {
                    file.size = size;
                }
            }

            auto ftime = entry.last_write_time(time_ec);
            if (!time_ec)
            {
                auto sysTime = std::chrono::clock_cast<std::chrono::system_clock>(ftime);
                file.modified = std::chrono::floor<std::chrono::seconds>(sysTime);
            }

            local_files.push_back(std::move(file));
            break;
        }
        case std::filesystem::file_type::unknown:
        {
            local_errors.push_back({entry.path(), ErrorKind::Unknown, NodeKind::File});
            continue;
        }
        default:
            continue;
        }
    }

    // flush all subdir, one lock acquisition per directory scan
    if (!local_dirs.empty())
    {
        active_tasks.fetch_add(static_cast<int>(local_dirs.size()), std::memory_order_relaxed);
        std::vector<DirectoryId> new_dir_ids;
        new_dir_ids.reserve(local_dirs.size());
        {
            std::unique_lock lock(dir_mutex);
            tree.directories[id].subdirs.reserve(local_dirs.size());
            for (auto& dir : local_dirs)
            {
                DirectoryId dirId = next_dir_id.fetch_add(1, std::memory_order_relaxed);
                dir.id = dirId;
                new_dir_ids.push_back(dirId);
                tree.directories.push_back(std::move(dir));
                tree.directories[id].subdirs.push_back(dirId);
            }
        }
        for (DirectoryId dirId : new_dir_ids)
        {
            submit_task(dirId);
        }
    }

    // update
    std::size_t base = 0;
    if (!local_arena.empty())
    {
        std::lock_guard lock(arena_mutex);
        base = tree.file_names.size();

        tree.file_names.insert(tree.file_names.end(), local_arena.begin(), local_arena.end());
    }

    // flush local files and errors, one lock acquisition per directory scan
    std::vector<FileId> local_file_ids;
    local_file_ids.reserve(local_files.size());
    {
        std::lock_guard lock(guard);
        for (auto& file : local_files)
        {
            FileId fid = next_file_id.fetch_add(1, std::memory_order_relaxed);
            file.id = fid;
            local_file_ids.push_back(fid);
            file.name.offset += base;
            tree.files.push_back(std::move(file));
        }
        for (auto& error : local_errors)
        {
            tree.errors.push_back(std::move(error));
        }
    }

    // update this directory's file list, shared lock here is fine,no two threads ever touch same id
    if (!local_file_ids.empty())
    {
        std::shared_lock lock(dir_mutex);
        tree.directories[id].files.insert(tree.directories[id].files.end(),
                                          local_file_ids.begin(),
                                          local_file_ids.end());
    }

    // a writes before this should be visible since we use this to determine if we are done scanning
    if (active_tasks.fetch_sub(1, std::memory_order_release) == 1)
    {
        active_tasks.notify_one();
    }
}

auto Scanner::scan(const std::filesystem::path& root, std::size_t num_threads) -> DirectoryTree
{
    // start time
    auto start = std::chrono::steady_clock::now();

    auto finish = [&]() -> DirectoryTree
    {
        tree.scan_duration = std::chrono::steady_clock::now() - start;
        return std::move(tree);
    };

    std::error_code ec;
    // absolute path that has no dot element
    const auto normalizedRoot = std::filesystem::weakly_canonical(root, ec);

    if (ec && ec != std::errc::permission_denied)
    {
        tree.errors.push_back({root, ErrorKind::NotFound, NodeKind::Directory});
        return finish();
    }

    if (!std::filesystem::exists(normalizedRoot))
    {
        tree.errors.push_back({normalizedRoot, ErrorKind::NotFound, NodeKind::Directory});
        return finish();
    }

    if (!std::filesystem::is_directory(normalizedRoot))
    {
        tree.errors.push_back({normalizedRoot, ErrorKind::IOError, NodeKind::Directory});
        return finish();
    }

    DirectoryNode root_node{};
    root_node.id = next_dir_id.fetch_add(1, std::memory_order_relaxed);
    root_node.parent = std::nullopt;
    root_node.path = normalizedRoot;
    tree.directories.push_back(root_node);
    tree.root = root_node.id;

    active_tasks.fetch_add(1, std::memory_order_relaxed);

    ThreadPool pool([this](DirectoryId id) { scan_directory(id); }, num_threads);

    // initialize function that sub threads would use
    submit_task = [&pool](DirectoryId id) { pool.submit(id); };

    pool.start(tree.root.value());

    // main thread sleeps until there is a fetch sub, wakes up to check if we are done scanning
    int expected;
    // pairs with the release on the fetch sub
    while ((expected = active_tasks.load(std::memory_order_relaxed)) != 0)
    {
        active_tasks.wait(expected);
    }

    return finish();
}

DirectoryTree build_tree(const std::filesystem::path& root)
{
    return Scanner{}.scan(root, std::jthread::hardware_concurrency());
}

DirectoryTree build_tree(const std::filesystem::path& root, std::size_t num_threads)
{
    return Scanner{}.scan(root, num_threads);
}
