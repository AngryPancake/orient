#include <orient/fs/dumper.hpp>
#include <orient/fs/trigram.hpp> // for `place_trigram`
#include <orient/util/charconv_t.hpp>
#include <algorithm>
#include <filesystem>

static void __place_a_name(orie::sv_t str, std::vector<std::byte>& d)
{
    uint16_t len16 = static_cast<uint16_t>(str.size());
    const std::byte* ptr = reinterpret_cast<const std::byte*>(&len16);
    d.insert(d.cend(), ptr, ptr + sizeof(uint16_t));
    ptr = reinterpret_cast<const std::byte*>(str.data());
    d.insert(d.cend(), ptr, ptr + sizeof(orie::char_t) * str.size());
}

static orie::char_t
__handle_unknown_dtype(const orie::char_t* fullp) noexcept {
    orie::stat_t stbuf;
    if (orie::stat(fullp, &stbuf) != 0)
        // Cannot stat? Dump it as a regular file
        return DT_REG;

    if (S_ISREG(stbuf.st_mode))
        return DT_REG;
    if (S_ISDIR(stbuf.st_mode))
        return DT_DIR;
    if (S_ISLNK(stbuf.st_mode))
        return DT_LNK;
    if (S_ISFIFO(stbuf.st_mode))
        return DT_FIFO;
    if (S_ISCHR(stbuf.st_mode))
        return DT_CHR;
    if (S_ISSOCK(stbuf.st_mode))
        return orie::char_t(DT_SOCK); // On Windows these are negative values
    if (S_ISBLK(stbuf.st_mode))
        return orie::char_t(DT_BLK);
    // Should not reach here, but don't crash so easily.
    orie::NATIVE_STDERR << NATIVE_PATH("Unknown file type: ") << fullp << '\n';
    return DT_REG;
}

namespace orie {
namespace dmp {

dumper::dir_info_t
dumper::fetch_dir_info(str_t& fullpath) {
    if (!_scan_roots.empty()) {
        sv_t parent(fullpath);
        if (parent.size() == 1)
            parent = {};
        dir_info_t branches;
        bool inside_root = false;
        for (const auto& root : _scan_roots) {
            if (parent == root ||
                (parent.size() > root.size() && parent.compare(0, root.size(), root) == 0 &&
                 parent[root.size()] == separator)) {
                inside_root = true;
                break;
            }
            if (root.size() > parent.size() && root.compare(0, parent.size(), parent) == 0 &&
                root[parent.size()] == separator) {
                const auto start = parent.size() + 1;
                const auto end = root.find(separator, start);
                auto child = root.substr(start, end - start);
                if (std::find(branches.first.begin(), branches.first.end(), child) ==
                    branches.first.end())
                    branches.first.push_back(std::move(child));
            }
        }
        if (!inside_root)
            return branches;
    }

    const orie::char_t* c_fullpath = fullpath.c_str();
#ifdef _WIN32
    if (c_fullpath[0] == separator)
        ++c_fullpath;
#endif
#ifdef _WIN32
    str_t drive_path;
    if (fullpath.size() == 3 && fullpath.back() == L':' && fullpath.front() == separator) {
        drive_path = fullpath.substr(1) + separator;
        c_fullpath = drive_path.c_str();
    }
#endif
    orie::dir_t* dirp = orie::opendir(c_fullpath);
    if (dirp == nullptr)
        return dir_info_t();
    orie::dirent_t* ent;
    dir_info_t res;

    while ((ent = orie::readdir(dirp)) != nullptr) {
        if (orie::strcmp(NATIVE_PATH("."), ent->d_name) == 0 ||
                orie::strcmp(NATIVE_PATH(".."), ent->d_name) == 0)
            continue;

        if (ent->d_type == DT_UNKNOWN) {
            size_t len_orig = fullpath.size();
            (fullpath += separator) += ent->d_name;
            ent->d_type = __handle_unknown_dtype(fullpath.c_str()
#ifdef _WIN32
                + (fullpath.front() == separator)
#endif
            );
            fullpath.erase(len_orig);
        }
        if (ent->d_type == DT_DIR) {
            res.first.emplace_back(ent->d_name);
            continue;
        }

        // from d_type to orie::category_type
        category_tag tag;
        switch (ent->d_type) {
        case DT_LNK:  tag = orie::link_tag; break;
        case DT_BLK:  tag = orie::blk_tag; break;
        case DT_FIFO: tag = orie::fifo_tag; break;
        case DT_SOCK: tag = orie::sock_tag; break;
        case DT_CHR:  tag = orie::char_tag; break;
        case DT_REG:  tag = orie::file_tag; break;
        default:
            // Should not reach, but don't crash because of this
            std::cerr << "Warning: unknown file type "
                      << static_cast<int>(ent->d_type) << '\n';
            continue; // Do not add it
        }
        res.second.emplace_back(1, orie::char_t(tag)) += ent->d_name;
    }

    orie::closedir(dirp);
    return res;
}

size_t dumper::dump_one(const str_t& fullpath, size_t basename_len, arr2d_writer& w,
                        const dir_info_t& info, size_t nth_file)
{
    auto& d = _index._unplaced_dat; // aliase
    sv_t basename_view(fullpath.c_str() + fullpath.size() - basename_len,
                       basename_len);

    // Dumps full path len and full path if group counter reaches `nfile_in_batch`
    if (nth_file % nfile_in_batch == 0) {
        _pos_of_batches.push_back(d.size());
        w.add_int(0, d.size());
        _chunk_of_batches.push_back(_index.chunk_count());
        w.add_int(1, _index.chunk_count());
        sv_t parent_view(fullpath.c_str(), fullpath.size() == basename_len ?
                         0 : fullpath.size() - basename_len - 1);
        d.push_back(std::byte(orie::next_group_tag));
        __place_a_name(parent_view, d);
    }

    // Dump dir tag, basename len and basename first
    d.push_back(std::byte(orie::dir_tag));
    __place_a_name(basename_view, d);
    place_trigram(basename_view, nth_file / nfile_in_batch, w);
    ++nth_file;

    // For each sub file, dump its file type, name length and name and
    // dump parent path (which is `fullpath` here) if group counter reaches 24
    for (const str_t& subfile_basename : info.second) {
        if (nth_file % nfile_in_batch == 0) {
            _pos_of_batches.push_back(d.size());
            w.add_int(0, d.size());
            _chunk_of_batches.push_back(_index.chunk_count());
            w.add_int(1, _index.chunk_count());
            d.push_back(std::byte(orie::next_group_tag));
            __place_a_name(sv_t(fullpath), d);
        }

        d.push_back(std::byte(subfile_basename.front()));
        basename_view = sv_t(subfile_basename.c_str() + 1,
                             subfile_basename.size() - 1);
        __place_a_name(basename_view, d);
        place_trigram(basename_view, nth_file / nfile_in_batch, w);
        ++nth_file;
    }
    return nth_file;
}

size_t dumper::dump_noconcur(str_t& fullpath, size_t basename_len, arr2d_writer& w,
                             const dir_info_t& info, size_t nth_file)
{
    nth_file = dump_one(fullpath, basename_len, w, info, nth_file);
    // Dump sub directories
    fullpath.push_back(separator);
    size_t subname_since = fullpath.size();
    for (const str_t& subdir_basename : info.first) {
        fullpath += subdir_basename;
        if (!is_pruned(fullpath))
            nth_file = dump_noconcur(fullpath, subdir_basename.size(), w,
                                     fetch_dir_info(fullpath), nth_file);
        fullpath.erase(subname_since);
    }

    // Dump dir pop tag
    fullpath.pop_back(); // Pop separator
    auto& d = _index._unplaced_dat; // aliase
    d.push_back(std::byte(dir_pop_tag));
    if (d.size() >= chunk_size_hint) {
        d.push_back(std::byte(next_chunk_tag));
        _index.add_last_chunk();
        if (!(_index.chunk_count() & 15))
            w.append_pending_to_file();
    }
    return nth_file;
}

size_t dumper::dump_concur(str_t& fullpath, size_t basename_len, arr2d_writer& w,
                           const dir_info_t& info, size_t nth_file)
{
    std::vector<std::future<dir_info_t>> sub_dir_infos(info.first.size());
    str_t fullpath_cpy(fullpath + separator);
    std::transform(info.first.begin(), info.first.end(), sub_dir_infos.begin(),
                   [this, &fullpath_cpy] (const str_t& basename) {
                    return _pool.enqueue([this, &fullpath_cpy, &basename] () {
                        str_t p = fullpath_cpy + basename;
                        if (is_pruned(p))
                            return dir_info_t();
                        return fetch_dir_info(p);
                    });
                   });

    // Dump dir tag, basename len, basename and sub files
    // while `fetch_dir_info` are running in background
    nth_file = dump_one(fullpath, basename_len, w, info, nth_file);
    // Dump sub directories
    fullpath.push_back(separator);
    size_t subname_since = fullpath.size();
    for (ptrdiff_t i = sub_dir_infos.size() - 1; i >= 0; i--) {
        const str_t& subdir_basename = info.first.at(i);
        fullpath += subdir_basename;
        dir_info_t subdir_info = sub_dir_infos[i].get();
        if (is_pruned(fullpath)) {
            fullpath.erase(subname_since);
            continue;
        }
        if (is_noconcur(fullpath))
            nth_file = dump_noconcur(fullpath, subdir_basename.size(), w,
                                     subdir_info, nth_file);
        else
            nth_file = dump_concur(fullpath, subdir_basename.size(), w,
                                   subdir_info, nth_file);
        fullpath.erase(subname_since);
    }

    // Dump dir pop tag
    auto& d = _index._unplaced_dat; // aliase
    fullpath.pop_back(); // Pop separator
    d.push_back(std::byte(dir_pop_tag));
    if (d.size() >= chunk_size_hint) {
        d.push_back(std::byte(next_chunk_tag));
        _index.add_last_chunk();
        if (!(_index.chunk_count() & 15))
            w.append_pending_to_file();
    }
    return nth_file;
}

void dumper::rebuild_database(bool check_single_root) {
    const auto roots = check_single_root && _scan_roots.empty()
        ? std::vector<str_t>{_root_path} : _scan_roots;
    for (const auto& root : roots) {
#ifdef _WIN32
        auto path = root.substr(1);
        if (path.size() == 2 && path.back() == L':')
            path.push_back(separator);
#else
        const auto& path = root;
#endif
        auto* dir = orie::opendir(path.c_str());
        if (dir == nullptr)
            throw std::runtime_error("Cannot open ROOT_PATH: " +
                                     std::filesystem::path(path).u8string());
        orie::closedir(dir);
    }
    _index.clear();
    _invidx.clear();
#ifdef _WIN32
    _invidx.close();
#endif
    _pos_of_batches.clear();
    _chunk_of_batches.clear();
    arr2d_writer w(_invidx.saving_path());
    size_t n_file;

    if (!_scan_roots.empty()) {
        str_t root;
        auto branches = fetch_dir_info(root);
        if (is_noconcur(_root_path))
            n_file = dump_noconcur(root, 0, w, branches, 0);
        else
            n_file = dump_concur(root, 0, w, branches, 0);
    } else if (_root_path.size() == 1) {
#ifdef _WIN32
        // On Windows, if root path is '\', dump all drives;
        // Dump fake root dir's metadata first.

        // Chunk number and in-chunk position of the fake root dir
        // which are both 0 because index is just cleared.
        _pos_of_batches.push_back(0);
        w.add_int(0, 0);
        _chunk_of_batches.push_back(_index.chunk_count());
        w.add_int(1, 0);
        // Parent path length (0), tag and name length (0)
        _index._unplaced_dat.assign({
            std::byte(next_group_tag), std::byte(), std::byte(),
            std::byte(dir_tag), std::byte(), std::byte(),
        }); 
        n_file = 1;

        // All drives are its sub dir
        for (str_t dri = L"\\A:\\"; dri[1] <= L'Z'; ++dri[1]) {
            if (::GetDriveTypeW(dri.c_str() + 1) != DRIVE_FIXED)
                continue;
            // For Windows drives only, '\' must be present
            // for its `stat` to return without error
            dir_info_t dri_info = fetch_dir_info(dri);
            dri.pop_back(); // dump_*concur must NOT have ending '\\'
            if (is_noconcur(dri) || is_noconcur(_root_path))
                n_file = dump_noconcur(dri, 2, w, dri_info, n_file);
            else n_file = dump_concur(dri, 2, w, dri_info, n_file);
            dri.push_back(separator);
        }

        _index._unplaced_dat.push_back(std::byte(dir_pop_tag));
#else
        dir_info_t root_info = fetch_dir_info(_root_path);
        str_t dummy;
        if (is_noconcur(_root_path))
            n_file = dump_noconcur(dummy, 0, w, root_info, 0);
        else n_file = dump_concur(dummy, 0, w, root_info, 0);
#endif

    } else {
        dir_info_t root_info = fetch_dir_info(_root_path);
#ifdef _WIN32
        // on Windows, if failed, append '\' and try again
        // since for Windows drives only, '\' must be present to fetch info
        if (root_info.first.empty() && root_info.second.empty()) {
            _root_path.push_back(separator);
            root_info = fetch_dir_info(_root_path);
            _root_path.pop_back();
        }
#endif

        if (is_noconcur(_root_path))
            n_file = dump_noconcur(_root_path, _root_path.size(), w, root_info, 0);
        else n_file = dump_concur(_root_path, _root_path.size(), w, root_info, 0);
    }

    if (n_file % nfile_in_batch == 0) {
        _index._unplaced_dat.push_back(std::byte(next_group_tag));
        _index._unplaced_dat.push_back(std::byte());
        _index._unplaced_dat.push_back(std::byte());
    }
    _index._unplaced_dat.push_back(std::byte(data_end_tag));
    _index.add_last_chunk();
    w.append_pending_to_file();
    _invidx.refresh();
    assert(_pos_of_batches.size() == _chunk_of_batches.size());

    // Having only a few files suggests permission errors while traversing 
    // filesystem. Due to internal implementation of `fs_data_iter`, a forward
    // index with only 1 file results undefined behavior.
    if (n_file <= 2)
        throw std::runtime_error("Too few files are read.");
}

dumper::dumper(sv_t database_path, fifo_thpool& pool)
    : _root_path({ separator }), _pool(pool)
    , _index(database_path, cached_chunk_cnt, false, false)
    , _invidx(str_t(database_path) + NATIVE_PATH("_inv"))
    , _pos_of_batches(arr2d_intersect::decompress_entire_line(0, &_invidx))
    , _chunk_of_batches(arr2d_intersect::decompress_entire_line(1, &_invidx)) {}

void dumper::move_file(str_t path) {
    _index.move_file(path.c_str());
    _invidx.move_file(std::move(path += NATIVE_PATH("_inv")));
}

void dumper::add_pruned_regex(str_t pattern) {
    if (pattern.empty())
        throw std::invalid_argument("IGNORED_REGEX requires a pattern");
    int error;
    PCRE2_SIZE offset;
    std::shared_ptr<pcre2_code> code(pcre2_compile(
        reinterpret_cast<PCRE2_SPTR>(pattern.data()), pattern.size(), 0,
        &error, &offset, nullptr), pcre2_code_free);
    if (!code) {
        PCRE2_UCHAR message[256]{};
        pcre2_get_error_message(error, message, 256);
        throw std::invalid_argument("IGNORED_REGEX at offset " + std::to_string(offset) +
            ": " + std::filesystem::path(reinterpret_cast<const char_t*>(message)).u8string());
    }
    _pruned_regexes.emplace_back(std::move(pattern), std::move(code));
}

static bool match_path_glob(sv_t pattern, sv_t path) {
    for (;;) {
        const auto pattern_end = pattern.find(separator);
        const auto path_end = path.find(separator);
        if ((pattern_end == sv_t::npos) != (path_end == sv_t::npos))
            return false;
        if (!glob_match(str_t(pattern.substr(0, pattern_end)).c_str(),
                        str_t(path.substr(0, path_end)).c_str(), false))
            return false;
        if (path_end == sv_t::npos)
            return true;
        pattern.remove_prefix(pattern_end + 1);
        path.remove_prefix(path_end + 1);
    }
}

bool dumper::is_pruned(const str_t& fullp) {
    for (const auto& root : _scan_roots) {
        if (root == fullp ||
            (root.size() > fullp.size() && root.compare(0, fullp.size(), fullp) == 0 &&
             root[fullp.size()] == separator))
            return false;
    }
    if (std::find(_pruned_paths.cbegin(), _pruned_paths.cend(), fullp) != _pruned_paths.cend())
        return true;
    sv_t path(fullp);
#ifdef _WIN32
    if (!path.empty() && path.front() == separator)
        path.remove_prefix(1);
#endif
    for (const auto& glob : _pruned_globs) {
        if (match_path_glob(glob, path))
            return true;
    }
    if (!_pruned_regexes.empty()) {
        thread_local std::unique_ptr<pcre2_match_data, decltype(&pcre2_match_data_free)>
            match(pcre2_match_data_create(1, nullptr), pcre2_match_data_free);
        for (const auto& regex : _pruned_regexes) {
            // Zero is also a match when the capture vector is too small.
            if (pcre2_match(regex.second.get(), reinterpret_cast<PCRE2_SPTR>(path.data()),
                            path.size(), 0, 0, match.get(), nullptr) >= 0)
                return true;
        }
    }
    return false;
}

bool dumper::is_noconcur(const str_t& fullp) {
    return std::find(_noconcur_paths.cbegin(), _noconcur_paths.cend(),
                     fullp) != _noconcur_paths.cend();
}

}
}
