// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "Walk.hxx"
#include "UpdateIO.hxx"
#include "Editor.hxx"
#include "UpdateDomain.hxx"
#include "db/DatabaseLock.hxx"
#include "db/Uri.hxx"
#include "db/plugins/simple/Directory.hxx"
#include "db/plugins/simple/Song.hxx"
#include "storage/StorageInterface.hxx"
#include "ExcludeList.hxx"
#include "protocol/Verify.hxx"
#include "fs/AllocatedPath.hxx"
#include "fs/Traits.hxx"
#include "fs/FileSystem.hxx"
#include "storage/FileInfo.hxx"
#include "input/InputStream.hxx"
#include "input/Error.hxx"
#include "input/WaitReady.hxx"
#include "uri/Extract.hxx"
#include "uri/Util.hxx"
#include "util/StringCompare.hxx"
#include "util/StringSplit.hxx"
#include "Log.hxx"

#include <cassert>
#include <cerrno>
#include <exception>
#include <forward_list>
#include <memory>

#include <string.h>
#include <stdlib.h>

using std::string_view_literals::operator""sv;

UpdateWalk::UpdateWalk(const UpdateConfig &_config,
		       EventLoop &_loop, DatabaseListener &_listener,
		       Storage &_storage) noexcept
	:config(_config), cancel(false),
	 storage(_storage),
	 editor(_loop, _listener)
{
}

static void
directory_set_stat(Directory &dir, const StorageFileInfo &info)
{
	dir.inode = info.inode;
	dir.device = info.device;
}

inline void
UpdateWalk::RemoveExcludedFromDirectory(Directory &directory,
					const ExcludeList &exclude_list) noexcept
{
	const ScopeDatabaseLock protect;

	directory.ForEachChildSafe([&](Directory &child){
		if (child.IsMount())
			/* mount points are always preserved */
			return;

		const auto name_fs =
			AllocatedPath::FromUTF8(child.GetName());

		if (name_fs.IsNull() || exclude_list.Check(name_fs)) {
			editor.DeleteDirectory(&child);
			modified = true;
		}
	});

	directory.ForEachSongSafe([&](Song &song){
		assert(&song.parent == &directory);

		const auto name_fs = AllocatedPath::FromUTF8(song.filename);
		if (name_fs.IsNull() || exclude_list.Check(name_fs)) {
			editor.DeleteSong(directory, &song);
			modified = true;
		}
	});
}

static void
UnmarkAllIn(Directory &directory) noexcept
{
	for (auto &i : directory.children)
		i.mark = false;

	for (auto &i : directory.songs)
		i.mark = false;

	for (auto &i : directory.playlists)
		i.mark = false;
}

inline void
UpdateWalk::PurgeDeletedFromDirectory(Directory &directory) noexcept
{
	directory.ForEachChildSafe([&](Directory &child){
		if (child.IsMount())
			/* mount points are always preserved */
			return;

		if (child.mark)
			return;

		/* the directory was deleted (or the plugin which
		   handles this "virtual" directory is unavailable) */

		editor.LockDeleteDirectory(&child);

		modified = true;
	});

	directory.ForEachSongSafe([&](Song &song){
		if (!song.mark) {
			/* the song file was deleted (or the decoder
			   plugin is unavailable) */

			editor.LockDeleteSong(directory, &song);

			modified = true;
		}
	});

	for (auto i = directory.playlists.begin(),
		     end = directory.playlists.end();
	     i != end;) {
		if (!i->mark) {
			const ScopeDatabaseLock protect;
			i = directory.playlists.erase(i);
			modified = true;
		} else
			++i;
	}
}

#ifndef _WIN32
static bool
update_directory_stat(Storage &storage, Directory &directory) noexcept
{
	StorageFileInfo info;
	if (!GetInfo(storage, directory.GetPath(), info))
		return false;

	directory_set_stat(directory, info);
	return true;
}
#endif

/**
 * Check the ancestors of the given #Directory and see if there's one
 * with the same device/inode number, building a loop.
 *
 * @return 1 if a loop was found, 0 if not, -1 on I/O error
 */
static int
FindAncestorLoop(Storage &storage, Directory *parent,
		 uint64_t inode, uint64_t device) noexcept
{
#ifndef _WIN32
	if (device == 0 && inode == 0)
		/* can't detect loops if the Storage does not support
		   these numbers */
		return 0;

	while (parent) {
		if (parent->device == 0 && parent->inode == 0 &&
		    !update_directory_stat(storage, *parent))
			return -1;

		if (parent->inode == inode && parent->device == device) {
			LogDebug(update_domain, "recursive directory found");
			return 1;
		}

		parent = parent->parent;
	}
#else
	(void)storage;
	(void)parent;
	(void)inode;
	(void)device;
#endif

	return 0;
}

unsigned
UpdateWalk::GetDepth(const Directory &directory) noexcept
{
	unsigned depth = 0;
	for (const Directory *i = directory.parent; i != nullptr; i = i->parent)
		++depth;
	return depth;
}

static bool
HasUtf8CueSibling(Storage &storage, const Directory &directory,
		  std::string_view name) noexcept
{
	if (!name.ends_with(".cue") || name.ends_with(".utf8.cue"))
		return false;

	std::string sibling{name.substr(0, name.size() - 4)};
	sibling += ".utf8.cue";

	try {
		storage.GetInfo(PathTraitsUTF8::Build(directory.GetPath(), sibling),
				false);
		return true;
	} catch (...) {
		return false;
	}
}

inline bool
UpdateWalk::UpdateRegularFile(Directory &directory,
			      const char *name,
			      const StorageFileInfo &info) noexcept
{
	const char *suffix = PathTraitsUTF8::GetFilenameSuffix(name);
	if (suffix == nullptr)
		return false;

	if (HasUtf8CueSibling(storage, directory, name))
		return false;

	return UpdateSongFile(directory, name, suffix, info) ||
		UpdateArchiveFile(directory, name, suffix, info) ||
		UpdatePlaylistFile(directory, name, suffix, info, nullptr);
}

void
UpdateWalk::UpdateDirectoryChild(Directory &directory,
				 const ExcludeList &exclude_list,
				 const char *name, const StorageFileInfo &info) noexcept
try {
	assert(PathTraitsUTF8::IsValidFilename(name));

	if (info.IsRegular()) {
		UpdateRegularFile(directory, name, info);
	} else if (info.IsDirectory()) {
		if (GetDepth(directory) >= MAX_DIRECTORY_DEPTH) {
			FmtError(update_domain,
				 "Directory nesting too deep: {:?}/{:?}"sv,
				 directory.GetPath(), name);
			return;
		}

		if (FindAncestorLoop(storage, &directory,
					info.inode, info.device))
			return;

		Directory *subdir;
		{
			const ScopeDatabaseLock protect;
			subdir = directory.MakeChild(name);

			if (subdir->IsMount())
				/* mount points are updated with their
				   own database, and must not be
				   modified (or deleted) here */
				return;
		}

		assert(&directory == subdir->parent);

		if (!UpdateDirectory(*subdir, exclude_list, info))
			editor.LockDeleteDirectory(subdir);
	} else {
		FmtDebug(update_domain,
			 "{} is not a directory, archive or music", name);
	}
} catch (...) {
	LogError(std::current_exception());
}

[[gnu::pure]]
bool
UpdateWalk::SkipSymlink(const Directory *directory,
			std::string_view utf8_name) const noexcept
{
#ifndef _WIN32
	const auto path_fs = storage.MapChildFS(directory->GetPath(),
						utf8_name);
	if (path_fs.IsNull())
		/* not a local file: don't skip */
		return false;

	const auto target = ReadLink(path_fs);
	if (target.IsNull())
		/* don't skip if this is not a symlink */
		return errno != EINVAL;

	if (!config.follow_inside_symlinks &&
	    !config.follow_outside_symlinks) {
		/* ignore all symlinks */
		return true;
	} else if (config.follow_inside_symlinks &&
		   config.follow_outside_symlinks) {
		/* consider all symlinks */
		return false;
	}

	if (target.IsAbsolute()) {
		/* if the symlink points to an absolute path, see if
		   that path is inside the music directory */
		const auto target_utf8 = target.ToUTF8();
		if (target_utf8.empty())
			return true;

		auto relative =
			storage.MapToRelativeUTF8(target_utf8.c_str());
		return relative.data() != nullptr && UriStaysInsideDepth(relative, 0)
			? !config.follow_inside_symlinks
			: !config.follow_outside_symlinks;
	}

	if (!UriStaysInsideDepth(target.c_str(), GetDepth(*directory)))
		/* the symlink points outside the music directory -
		   skip it if such symlinks are not allowed */
		return !config.follow_outside_symlinks;

	/* we are still in the music directory, so this symlink points
	   to a song which is already in the database - skip according
	   to the follow_inside_symlinks param*/
	return !config.follow_inside_symlinks;
#else
	/* no symlink checking on WIN32 */

	(void)directory;
	(void)utf8_name;

	return false;
#endif
}

static void
LoadExcludeListOrThrow(Storage &storage, const Directory &directory,
		       ExcludeList &exclude_list)
{
	Mutex mutex;
	auto is = storage.OpenFile(PathTraitsUTF8::Build(directory.GetPath(),
							 ".mpdignore"),
				   mutex);
	LockWaitReady(*is);
	exclude_list.Load(std::move(is));
}

static void
LoadExcludeListOrLog(Storage &storage, const Directory &directory,
		     ExcludeList &exclude_list) noexcept
{
	try {
		LoadExcludeListOrThrow(storage, directory, exclude_list);
	} catch (...) {
		if (!IsFileNotFound(std::current_exception()))
			LogError(std::current_exception());
	}
}

bool
UpdateWalk::UpdateDirectory(Directory &directory,
			    const ExcludeList &exclude_list,
			    const StorageFileInfo &info) noexcept
{
	assert(info.IsDirectory());

	directory_set_stat(directory, info);

	std::unique_ptr<StorageDirectoryReader> reader;

	try {
		reader = storage.OpenDirectory(directory.GetPath());
	} catch (...) {
		LogError(std::current_exception());
		return false;
	}

	ExcludeList child_exclude_list(exclude_list);
	LoadExcludeListOrLog(storage, directory, child_exclude_list);

	if (!child_exclude_list.IsEmpty())
		RemoveExcludedFromDirectory(directory, child_exclude_list);

	UnmarkAllIn(directory);

	const char *name_utf8;
	while (!cancel && (name_utf8 = reader->Read()) != nullptr) {
		/* guaranteed by the StorageDirectoryReader API */
		assert(PathTraitsUTF8::IsValidFilename(name_utf8));

		if (!VerifySeenFilenameUTF8(name_utf8)) {
			FmtWarning(update_domain,
				   "Skipping invalid UTF-8 or newline in filename {}/{:?}",
				   directory.GetPath(), name_utf8);
			continue;
		}

		{
			const auto name_fs = AllocatedPath::FromUTF8(name_utf8);
			if (name_fs.IsNull() || child_exclude_list.Check(name_fs))
				continue;
		}

		if (SkipSymlink(&directory, name_utf8)) {
			modified |= editor.DeleteNameIn(directory, name_utf8);
			continue;
		}

		StorageFileInfo info2;
		if (!GetInfo(*reader, info2)) {
			modified |= editor.DeleteNameIn(directory, name_utf8);
			continue;
		}

		UpdateDirectoryChild(directory, child_exclude_list, name_utf8, info2);
	}

	PurgeDeletedFromDirectory(directory);

	directory.mtime = info.mtime;
	directory.mark = true;

	return true;
}

inline Directory *
UpdateWalk::DirectoryMakeChildChecked(Directory &parent,
				      std::string_view name_utf8) noexcept
{
	Directory *directory;
	{
		const ScopeDatabaseLock protect;
		directory = parent.FindChild(name_utf8);
	}

	if (directory != nullptr) {
		if (directory->IsMount())
			directory = nullptr;

		return directory;
	}

	const auto uri = PathTraitsUTF8::Build(parent.GetPath(), name_utf8);
	StorageFileInfo info;
	if (!GetInfo(storage, uri.c_str(), info) ||
	    FindAncestorLoop(storage, &parent, info.inode, info.device))
		return nullptr;

	if (SkipSymlink(&parent, name_utf8))
		return nullptr;

	/* if we're adding directory paths, make sure to delete filenames
	   with potentially the same name */
	{
		const ScopeDatabaseLock protect;
		Song *conflicting = parent.FindSong(name_utf8);
		if (conflicting)
			editor.DeleteSong(parent, conflicting);

		directory = parent.CreateChild(name_utf8);
	}

	directory_set_stat(*directory, info);
	return directory;
}

inline void
UpdateWalk::UpdateUri(Directory &root, const char *uri) noexcept
try {
	Directory *parent = &root;

	/* Keep each parent list alive while descending, just as the
	   recursive UpdateDirectory() does for a full scan. */
	std::forward_list<ExcludeList> exclude_lists(1);
	LoadExcludeListOrLog(storage, root, exclude_lists.front());

	std::string_view remaining{uri};
	while (true) {
		const auto [part, rest] = Split(remaining, '/');
		if (part.empty())
			return;

		const auto name_fs = AllocatedPath::FromUTF8(part);
		if (name_fs.IsNull() || exclude_lists.front().Check(name_fs)) {
			modified |= editor.DeleteNameIn(*parent, part);
			return;
		}

		if (rest.data() == nullptr)
			break;

		parent = DirectoryMakeChildChecked(*parent, part);
		if (parent == nullptr)
			return;

		exclude_lists.emplace_front(exclude_lists.front());
		LoadExcludeListOrLog(storage, *parent, exclude_lists.front());
		remaining = rest;
	}

	const char *name = remaining.data();

	StorageFileInfo info;
	const bool exists = !SkipSymlink(parent, name) && GetInfo(storage, uri, info);
	if (exists)
		UpdateDirectoryChild(*parent, exclude_lists.front(), name, info);
	else
		modified |= editor.DeleteNameIn(*parent, name);

	/* A file-only update bypasses the parent directory's mark/sweep.
	   Reconcile the other spelling when a UTF-8 sidecar comes or goes. */
	if (RemoveSuffix(remaining, ".utf8.cue"sv)) {
		std::string plain{remaining};
		plain += ".cue";
		if (plain.ends_with(".utf8.cue"sv))
			return;

		if (exists && info.IsRegular()) {
			const ScopeDatabaseLock protect;
			if (auto *old = parent->FindChild(plain);
			    old != nullptr && old->IsPlaylist()) {
				editor.DeleteDirectory(old);
				modified = true;
			}
			modified |= parent->playlists.erase(plain);
		} else if (!exists && directory_child_is_regular(storage, *parent, plain))
			UpdateUri(root, PathTraitsUTF8::Build(parent->GetPath(), plain).c_str());
	}
} catch (...) {
	LogError(std::current_exception());
}

bool
UpdateWalk::Walk(Directory &root, const char *path, bool discard) noexcept
{
	walk_discard = discard;
	modified = false;

	if (path != nullptr && !isRootDirectory(path)) {
		UpdateUri(root, path);
	} else {
		StorageFileInfo info;
		if (!GetInfo(storage, "", info))
			return false;

		if (!info.IsDirectory()) {
			/* hide username/password */
			auto uri = storage.MapUTF8("");
			if (auto without_auth = UriRemoveAuth(uri);
			    !without_auth.empty())
				uri = std::move(without_auth);

			FmtError(update_domain, "Not a directory: {:?}", uri);
			return false;
		}

		ExcludeList exclude_list;

		UpdateDirectory(root, exclude_list, info);
	}

	{
		const ScopeDatabaseLock protect;
		root.ClearInPlaylist();
		root.ResolvePlaylistTargets([this](Song &song){
			editor.DeleteSong(song.parent, &song);
			modified = true;
		});
	}

	return modified;
}
