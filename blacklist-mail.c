/*
 * Blacklist Mail - an Evolution plugin
 *
 * Adds "Mark as Blacklisted" and "Remove from Blacklist" to the message
 * context menus. Blacklisting sets a keyword on the message and moves it to
 * the "Blacklisted" folder of the account it lives in, creating the folder
 * when needed. Removing clears the keyword and moves it back to the Inbox.
 *
 * Blacklisting also remembers the sender, whose new messages are then moved
 * from any Inbox as they arrive, until removed from the blacklist.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <errno.h>
#include <string.h>

#include <glib.h>

#include <camel/camel.h>
#include <libemail-engine/libemail-engine.h>

#include <shell/e-shell-view.h>
#include <shell/e-shell-content.h>
#include <shell/e-shell-backend.h>
#include <mail/e-mail-browser.h>
#include <mail/e-mail-reader.h>
#include <mail/e-mail-view.h>
#include <mail/em-event.h>

#define BLACKLIST_FOLDER  "Blacklisted"
#define BLACKLIST_KEYWORD "$Blacklisted"

/* Tolerated difference between the clock here and on the mail server */
#define CLOCK_SKEW_SECS (10 * 60)

/* Entry points, looked up by name from the .eplug file */
gint		e_plugin_lib_enable		(EPlugin *ep,
						 gint enable);
gboolean	blacklist_mail_shell_view_init	(EUIManager *ui_manager,
						 EShellView *shell_view);
gboolean	blacklist_mail_browser_init	(EUIManager *ui_manager,
						 EMailBrowser *browser);
void		blacklist_mail_folder_changed	(EPlugin *ep,
						 EMEventTargetFolder *target);

/* Held while moving messages, to not move the same message twice */
static GMutex move_lock;

typedef struct _JobData {
	CamelFolder *folder;
	GPtrArray *uids;
	gboolean blacklist;
} JobData;

static void
job_data_free (gpointer ptr)
{
	JobData *job = ptr;

	g_clear_object (&job->folder);
	g_clear_pointer (&job->uids, g_ptr_array_unref);
	g_free (job);
}

static gboolean
is_blacklist_folder_name (const gchar *full_name)
{
	const gchar *slash;

	if (!full_name)
		return FALSE;

	/* Some IMAP servers keep every folder below INBOX */
	slash = strrchr (full_name, '/');

	return g_strcmp0 (slash ? slash + 1 : full_name, BLACKLIST_FOLDER) == 0;
}

static gboolean
is_blacklist_folder (CamelFolder *folder)
{
	return is_blacklist_folder_name (camel_folder_get_full_name (folder));
}

static gboolean
get_keyword (CamelFolder *folder,
	     const gchar *uid)
{
	CamelMessageInfo *info;
	gboolean is_set;

	info = camel_folder_get_message_info (folder, uid);
	if (!info)
		return FALSE;

	is_set = camel_message_info_get_user_flag (info, BLACKLIST_KEYWORD);
	g_object_unref (info);

	return is_set;
}

/* Returns whether the keyword changed */
static gboolean
set_keyword (CamelFolder *folder,
	     const gchar *uid,
	     gboolean state)
{
	CamelMessageInfo *info;
	gboolean changed;

	info = camel_folder_get_message_info (folder, uid);
	if (!info)
		return FALSE;

	changed = camel_message_info_set_user_flag (info, BLACKLIST_KEYWORD, state);
	g_object_unref (info);

	return changed;
}

/* Search folders only reference messages stored elsewhere; find the folder and
 * UID the message really has. Free the output with g_object_unref() and g_free(). */
static gboolean
resolve_message (CamelFolder *folder,
		 const gchar *uid,
		 CamelFolder **out_folder,
		 gchar **out_uid)
{
	*out_folder = NULL;
	*out_uid = NULL;

	if (!CAMEL_IS_VEE_FOLDER (folder)) {
		*out_folder = g_object_ref (folder);
		*out_uid = g_strdup (uid);
		return TRUE;
	}

	em_utils_get_real_folder_and_message_uid (folder, uid, out_folder, NULL, out_uid);

	if (!*out_folder || !*out_uid) {
		g_clear_object (out_folder);
		g_clear_pointer (out_uid, g_free);
		return FALSE;
	}

	return TRUE;
}

/* ---- Blocked senders ---- */

/* The file has one sender per line, as "address [unix-time-when-blocked]".
 * It is read on each use, thus it can be edited by hand. */
static GMutex senders_lock;

static gchar *
senders_build_filename (void)
{
	return g_build_filename (e_get_user_config_dir (), "blacklist-mail", "senders.txt", NULL);
}

/* Returns gchar *address ~> gint64 *when; call with the senders_lock held */
static GHashTable *
senders_load_locked (GError **error)
{
	GHashTable *senders;
	GError *local_error = NULL;
	gchar *filename, *content = NULL;
	gchar **lines;
	guint ii;

	senders = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
	filename = senders_build_filename ();

	if (!g_file_get_contents (filename, &content, NULL, &local_error)) {
		g_free (filename);

		if (g_error_matches (local_error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
			g_clear_error (&local_error);
			return senders;
		}

		/* Do not pretend it is empty, it would be overwritten */
		g_propagate_error (error, local_error);
		g_hash_table_destroy (senders);
		return NULL;
	}

	lines = g_strsplit (content, "\n", -1);

	for (ii = 0; lines[ii]; ii++) {
		gchar *line = g_strstrip (lines[ii]);
		gsize len = strcspn (line, " \t");
		gint64 *when;

		if (!len)
			continue;

		when = g_new0 (gint64, 1);
		*when = g_ascii_strtoll (line + len, NULL, 10);

		g_hash_table_insert (senders, g_ascii_strdown (line, len), when);
	}

	g_strfreev (lines);
	g_free (content);
	g_free (filename);

	return senders;
}

static gboolean
senders_save_locked (GHashTable *senders,
		     GError **error)
{
	GHashTableIter iter;
	GString *content;
	gpointer key, value;
	gchar *filename, *dirname;
	gboolean success;

	content = g_string_new (NULL);

	g_hash_table_iter_init (&iter, senders);
	while (g_hash_table_iter_next (&iter, &key, &value))
		g_string_append_printf (content, "%s %" G_GINT64_FORMAT "\n", (const gchar *) key, *((gint64 *) value));

	filename = senders_build_filename ();
	dirname = g_path_get_dirname (filename);

	if (g_mkdir_with_parents (dirname, 0700) == 0) {
		success = g_file_set_contents_full (filename, content->str, content->len,
			G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
	} else {
		gint errn = errno;

		g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (errn),
			"Cannot create folder \"%s\": %s", dirname, g_strerror (errn));
		success = FALSE;
	}

	g_string_free (content, TRUE);
	g_free (dirname);
	g_free (filename);

	return success;
}

/* Adds the @addresses to the blocked senders, or removes them */
static gboolean
senders_update (GPtrArray *addresses, /* gchar * */
		gboolean block,
		GError **error)
{
	GHashTable *senders;
	gboolean changed = FALSE, success = TRUE;
	guint ii;

	if (!addresses->len)
		return TRUE;

	g_mutex_lock (&senders_lock);

	senders = senders_load_locked (error);
	if (!senders) {
		g_mutex_unlock (&senders_lock);
		return FALSE;
	}

	for (ii = 0; ii < addresses->len; ii++) {
		const gchar *address = g_ptr_array_index (addresses, ii);

		if (!block) {
			changed = g_hash_table_remove (senders, address) || changed;
		} else if (!g_hash_table_contains (senders, address)) {
			gint64 *when = g_new0 (gint64, 1);

			*when = g_get_real_time () / G_USEC_PER_SEC;
			g_hash_table_insert (senders, g_strdup (address), when);
			changed = TRUE;
		}
	}

	if (changed)
		success = senders_save_locked (senders, error);

	g_hash_table_destroy (senders);
	g_mutex_unlock (&senders_lock);

	return success;
}

/* Returns NULL when there is no usable address */
static gchar *
dup_sender_address (const CamelMessageInfo *info)
{
	CamelInternetAddress *addresses;
	const gchar *from, *address = NULL;
	gchar *result = NULL;
	gint ii;

	from = camel_message_info_get_from (info);
	if (!from || !*from)
		return NULL;

	addresses = camel_internet_address_new ();

	camel_address_unformat (CAMEL_ADDRESS (addresses), from);

	/* An unquoted comma in the name, "Doe, John <john@...>", splits
	 * into two, thus use the first which looks like an address. */
	for (ii = 0; !result && camel_internet_address_get (addresses, ii, NULL, &address); ii++) {
		if (address && strchr (address, '@') && !strpbrk (address, " \t\r\n"))
			result = g_ascii_strdown (address, -1);
	}

	g_object_unref (addresses);

	return result;
}

static void
add_sender_address (GPtrArray *addresses,
		    CamelFolder *folder,
		    const gchar *uid)
{
	CamelMessageInfo *info;
	gchar *address;

	info = camel_folder_get_message_info (folder, uid);
	if (!info)
		return;

	address = dup_sender_address (info);
	if (address)
		g_ptr_array_add (addresses, address);

	g_object_unref (info);
}

/* Blocking user's own address would hide copies of messages sent to self */
static void
remove_own_addresses (GPtrArray *addresses,
		      CamelFolder *folder)
{
	CamelSession *session;
	guint ii;

	session = camel_service_ref_session (CAMEL_SERVICE (camel_folder_get_parent_store (folder)));

	if (E_IS_MAIL_SESSION (session)) {
		ESourceRegistry *registry = e_mail_session_get_registry (E_MAIL_SESSION (session));

		for (ii = addresses->len; ii > 0; ii--) {
			if (em_utils_address_is_user (registry, g_ptr_array_index (addresses, ii - 1), FALSE))
				g_ptr_array_remove_index (addresses, ii - 1);
		}
	}

	g_clear_object (&session);
}

/* ---- Worker thread ---- */

typedef gboolean (* FolderMatchFunc) (const CamelFolderInfo *info);

static gboolean
match_blacklist (const CamelFolderInfo *info)
{
	return !(info->flags & (CAMEL_FOLDER_NOSELECT | CAMEL_FOLDER_VIRTUAL)) &&
		is_blacklist_folder_name (info->full_name);
}

static gboolean
match_inbox (const CamelFolderInfo *info)
{
	return (info->flags & CAMEL_FOLDER_TYPE_MASK) == CAMEL_FOLDER_TYPE_INBOX;
}

static const CamelFolderInfo *
find_folder_info (const CamelFolderInfo *info,
		  FolderMatchFunc match)
{
	/* Check whole level first, to prefer folders closer to the root */
	const CamelFolderInfo *iter, *found;

	for (iter = info; iter; iter = iter->next) {
		if (match (iter))
			return iter;
	}

	for (iter = info; iter; iter = iter->next) {
		found = find_folder_info (iter->child, match);
		if (found)
			return found;
	}

	return NULL;
}

static gchar *
dup_folder_name (CamelStore *store,
		 FolderMatchFunc match,
		 CamelStoreGetFolderInfoFlags extra_flags,
		 GCancellable *cancellable)
{
	CamelFolderInfo *root;
	const CamelFolderInfo *found;
	gchar *full_name;

	root = camel_store_get_folder_info_sync (store, NULL,
		CAMEL_STORE_FOLDER_INFO_RECURSIVE |
		CAMEL_STORE_FOLDER_INFO_FAST |
		CAMEL_STORE_FOLDER_INFO_NO_VIRTUAL | extra_flags,
		cancellable, NULL);

	found = find_folder_info (root, match);
	full_name = found ? g_strdup (found->full_name) : NULL;
	camel_folder_info_free (root);

	return full_name;
}

static CamelFolder *
ref_blacklist_folder_sync (CamelStore *store,
			   GCancellable *cancellable,
			   GError **error)
{
	CamelFolder *folder;
	gchar *full_name;

	full_name = dup_folder_name (store, match_blacklist, 0, cancellable);

	/* It can be created by another client, thus unknown here yet */
	if (!full_name)
		full_name = dup_folder_name (store, match_blacklist, CAMEL_STORE_FOLDER_INFO_REFRESH, cancellable);

	if (!full_name) {
		CamelFolderInfo *info;

		info = camel_store_create_folder_sync (store, "", BLACKLIST_FOLDER, cancellable, error);
		if (!info)
			return NULL;

		/* IMAP returns the name without the namespace prefix, "Blacklisted"
		 * for what is "INBOX/Blacklisted", thus look up the real one. */
		full_name = dup_folder_name (store, match_blacklist, 0, cancellable);
		if (!full_name)
			full_name = g_strdup (info->full_name);

		camel_folder_info_free (info);
	}

	/* Otherwise it might not be shown in the folder tree */
	if (CAMEL_IS_SUBSCRIBABLE (store) &&
	    !camel_subscribable_folder_is_subscribed (CAMEL_SUBSCRIBABLE (store), full_name)) {
		camel_subscribable_subscribe_folder_sync (CAMEL_SUBSCRIBABLE (store), full_name, cancellable, NULL);
	}

	folder = camel_store_get_folder_sync (store, full_name, CAMEL_STORE_FOLDER_NONE, cancellable, error);
	g_free (full_name);

	return folder;
}

static CamelFolder *
ref_inbox_folder_sync (CamelStore *store,
		       GCancellable *cancellable,
		       GError **error)
{
	CamelFolder *folder;
	gchar *full_name;

	full_name = dup_folder_name (store, match_inbox, 0, cancellable);
	if (!full_name)
		return camel_store_get_inbox_folder_sync (store, cancellable, error);

	folder = camel_store_get_folder_sync (store, full_name, CAMEL_STORE_FOLDER_NONE, cancellable, error);
	g_free (full_name);

	return folder;
}

/* The @folder is a real folder here, never a search folder */
static gboolean
process_folder_sync (CamelFolder *folder,
		     GPtrArray *uids,
		     gboolean blacklist,
		     GCancellable *cancellable,
		     GError **error)
{
	CamelStore *store = camel_folder_get_parent_store (folder);
	CamelFolder *destination = NULL;
	GError *local_error = NULL;
	GPtrArray *changed;
	gboolean success = TRUE;
	guint ii;

	/* Messages un-blacklisted outside of the Blacklisted folder stay where
	 * they are, because the user could file them there on purpose. */
	if (blacklist != is_blacklist_folder (folder)) {
		destination = blacklist ?
			ref_blacklist_folder_sync (store, cancellable, error) :
			ref_inbox_folder_sync (store, cancellable, error);
		if (!destination)
			return FALSE;
	}

	changed = g_ptr_array_new ();
	camel_folder_freeze (folder);

	for (ii = 0; ii < uids->len; ii++) {
		gchar *uid = g_ptr_array_index (uids, ii);

		if (set_keyword (folder, uid, blacklist))
			g_ptr_array_add (changed, uid);
	}

	/* Save the keyword before the move; a server-side
	 * move carries only what the server knows about. */
	if (changed->len)
		success = camel_folder_synchronize_sync (folder, FALSE, cancellable, &local_error);

	if (success && destination && destination != folder) {
		camel_folder_freeze (destination);
		success = camel_folder_transfer_messages_to_sync (folder, uids, destination,
			TRUE, NULL, cancellable, &local_error);
		camel_folder_thaw (destination);

		/* Local folders can report success even with the error set */
		if (local_error)
			success = FALSE;

		if (success)
			camel_folder_synchronize_sync (destination, FALSE, cancellable, NULL);
	}

	/* Do not leave the message half-done */
	if (!success && changed->len) {
		for (ii = 0; ii < changed->len; ii++)
			set_keyword (folder, g_ptr_array_index (changed, ii), !blacklist);

		camel_folder_synchronize_sync (folder, FALSE, cancellable, NULL);
	}

	camel_folder_thaw (folder);
	g_ptr_array_unref (changed);
	g_clear_object (&destination);

	if (local_error)
		g_propagate_error (error, local_error);

	return success;
}

static void
blacklist_job_thread (EAlertSinkThreadJobData *job_data,
		      gpointer user_data,
		      GCancellable *cancellable,
		      GError **error)
{
	JobData *job = user_data;
	GHashTable *by_folder; /* CamelFolder * ~> GPtrArray { gchar *uid } */
	GHashTableIter iter;
	GPtrArray *addresses;
	gpointer key, value;
	gboolean success = TRUE;
	guint ii;

	addresses = g_ptr_array_new_with_free_func (g_free);

	/* Search folders and unified inboxes can mix messages from
	 * several accounts, thus work with the real folders. */
	by_folder = g_hash_table_new_full (g_direct_hash, g_direct_equal,
		g_object_unref, (GDestroyNotify) g_ptr_array_unref);

	for (ii = 0; ii < job->uids->len; ii++) {
		CamelFolder *real_folder = NULL;
		GPtrArray *real_uids;
		gchar *real_uid = NULL;

		if (!resolve_message (job->folder, g_ptr_array_index (job->uids, ii), &real_folder, &real_uid))
			continue;

		add_sender_address (addresses, real_folder, real_uid);

		/* Skip those already in the desired state */
		if (job->blacklist ?
		    (is_blacklist_folder (real_folder) && get_keyword (real_folder, real_uid)) :
		    (!is_blacklist_folder (real_folder) && !get_keyword (real_folder, real_uid))) {
			g_object_unref (real_folder);
			g_free (real_uid);
			continue;
		}

		real_uids = g_hash_table_lookup (by_folder, real_folder);
		if (real_uids) {
			g_object_unref (real_folder);
		} else {
			real_uids = g_ptr_array_new_with_free_func (g_free);
			g_hash_table_insert (by_folder, real_folder, real_uids);
		}

		g_ptr_array_add (real_uids, real_uid);
	}

	if (job->blacklist)
		remove_own_addresses (addresses, job->folder);
	else /* Before the move, otherwise the message could be moved right back */
		success = senders_update (addresses, FALSE, error);

	g_mutex_lock (&move_lock);

	g_hash_table_iter_init (&iter, by_folder);
	while (success && g_hash_table_iter_next (&iter, &key, &value))
		success = process_folder_sync (key, value, job->blacklist, cancellable, error);

	g_mutex_unlock (&move_lock);

	if (success && job->blacklist)
		senders_update (addresses, TRUE, error);

	g_ptr_array_unref (addresses);
	g_hash_table_destroy (by_folder);
}

/* ---- New messages ---- */

typedef struct _ScanData {
	CamelStore *store;
	gchar *folder_name;
} ScanData;

static void
scan_data_free (gpointer ptr)
{
	ScanData *scan = ptr;

	g_clear_object (&scan->store);
	g_free (scan->folder_name);
	g_free (scan);
}

static gboolean
should_move_new_message (const CamelMessageInfo *info,
			 GHashTable *senders)
{
	const gint64 *when;
	gchar *address;
	gint64 received;

	if (camel_message_info_get_flags (info) & (CAMEL_MESSAGE_SEEN | CAMEL_MESSAGE_DELETED | CAMEL_MESSAGE_JUNK))
		return FALSE;

	address = dup_sender_address (info);
	when = address ? g_hash_table_lookup (senders, address) : NULL;
	g_free (address);

	if (!when)
		return FALSE;

	/* Leave alone what was there before the sender had been blocked */
	received = camel_message_info_get_date_received (info);
	if (received <= 0)
		received = camel_message_info_get_date_sent (info);

	return received + CLOCK_SKEW_SECS >= *when;
}

static void
scan_inbox_thread (CamelSession *session,
		   GCancellable *cancellable,
		   gpointer user_data,
		   GError **error)
{
	ScanData *scan = user_data;
	CamelFolder *folder;
	GHashTable *senders;
	GPtrArray *unread = NULL, *uids;
	guint ii;

	g_mutex_lock (&senders_lock);
	senders = senders_load_locked (error);
	g_mutex_unlock (&senders_lock);

	if (!senders)
		return;

	if (!g_hash_table_size (senders)) {
		g_hash_table_destroy (senders);
		return;
	}

	folder = camel_store_get_folder_sync (scan->store, scan->folder_name, CAMEL_STORE_FOLDER_NONE, cancellable, error);
	if (!folder) {
		g_hash_table_destroy (senders);
		return;
	}

	g_mutex_lock (&move_lock);

	uids = g_ptr_array_new_with_free_func (g_free);

	if (camel_folder_search_sync (folder, "(match-all (not (system-flag \"Seen\")))", &unread, cancellable, error)) {
		for (ii = 0; unread && ii < unread->len; ii++) {
			const gchar *uid = g_ptr_array_index (unread, ii);
			CamelMessageInfo *info;

			info = camel_folder_get_message_info (folder, uid);
			if (info && should_move_new_message (info, senders))
				g_ptr_array_add (uids, g_strdup (uid));

			g_clear_object (&info);
		}

		if (uids->len)
			process_folder_sync (folder, uids, TRUE, cancellable, error);
	}

	g_mutex_unlock (&move_lock);

	g_clear_pointer (&unread, g_ptr_array_unref);
	g_ptr_array_unref (uids);
	g_object_unref (folder);
	g_hash_table_destroy (senders);
}

/* The event's count of new messages skips those received out of order, thus
 * also check whether the unread count raised since the last time. */
static gboolean
can_have_new_messages (CamelSession *session,
		       EMEventTargetFolder *target,
		       const gchar *folder_name)
{
	static GHashTable *last_unread = NULL; /* gchar *folder_uri ~> guint */
	CamelFolder *folder;
	guint unread, previous;

	folder = mail_folder_cache_ref_folder (
		e_mail_session_get_folder_cache (E_MAIL_SESSION (session)), target->store, folder_name);
	if (!folder)
		return target->new > 0;

	unread = camel_folder_summary_get_unread_count (camel_folder_get_folder_summary (folder));
	g_object_unref (folder);

	if (!last_unread)
		last_unread = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

	previous = GPOINTER_TO_UINT (g_hash_table_lookup (last_unread, target->folder_name));
	g_hash_table_insert (last_unread, g_strdup (target->folder_name), GUINT_TO_POINTER (unread));

	return target->new > 0 || unread > previous;
}

/* Called in the main thread, only when the plugin is enabled */
void
blacklist_mail_folder_changed (EPlugin *ep,
			       EMEventTargetFolder *target)
{
	CamelSession *session;
	gchar *filename, *folder_name = NULL;
	gboolean has_senders;

	if (!target->is_inbox || !(camel_store_get_flags (target->store) & CAMEL_STORE_CAN_EDIT_FOLDERS))
		return;

	filename = senders_build_filename ();
	has_senders = g_file_test (filename, G_FILE_TEST_EXISTS);
	g_free (filename);

	if (!has_senders)
		return;

	session = camel_service_ref_session (CAMEL_SERVICE (target->store));

	/* The target's folder_name is a folder URI */
	if (E_IS_MAIL_SESSION (session) &&
	    e_mail_folder_uri_parse (session, target->folder_name, NULL, &folder_name, NULL) &&
	    can_have_new_messages (session, target, folder_name)) {
		ScanData *scan;

		scan = g_new0 (ScanData, 1);
		scan->store = g_object_ref (target->store);
		scan->folder_name = g_steal_pointer (&folder_name);

		camel_session_submit_job (session, "Checking new messages for blacklisted senders",
			scan_inbox_thread, scan, scan_data_free);
	}

	g_free (folder_name);
	g_clear_object (&session);
}

/* ---- User interface ---- */

static void
submit_job (EMailReader *reader,
	    gboolean blacklist)
{
	EActivity *activity;
	JobData *job;

	job = g_new0 (JobData, 1);
	job->folder = e_mail_reader_ref_folder (reader);
	job->uids = e_mail_reader_get_selected_uids_with_collapsed_threads (reader);
	job->blacklist = blacklist;

	if (!job->folder || !job->uids || !job->uids->len) {
		job_data_free (job);
		return;
	}

	activity = e_alert_sink_submit_thread_job (
		e_mail_reader_get_alert_sink (reader),
		blacklist ? "Moving messages to the blacklist" : "Removing messages from the blacklist",
		"builtin:error",
		blacklist ? "Failed to blacklist messages" : "Failed to remove messages from the blacklist",
		blacklist_job_thread, job, job_data_free);

	if (activity) {
		e_shell_backend_add_activity (E_SHELL_BACKEND (e_mail_reader_get_backend (reader)), activity);
		g_object_unref (activity);
	}
}

static void
action_blacklist_add_cb (EUIAction *action,
			 GVariant *parameter,
			 gpointer user_data)
{
	submit_job (E_MAIL_READER (user_data), TRUE);
}

static void
action_blacklist_remove_cb (EUIAction *action,
			    GVariant *parameter,
			    gpointer user_data)
{
	submit_job (E_MAIL_READER (user_data), FALSE);
}

static void
update_actions_cb (EMailReader *reader,
		   guint32 state,
		   EUIManager *ui_manager)
{
	EUIAction *add_action, *remove_action;
	CamelFolder *folder;
	gboolean can_add = FALSE, can_remove = FALSE;

	folder = e_mail_reader_ref_folder (reader);

	if (folder && (state & (E_MAIL_READER_SELECTION_SINGLE | E_MAIL_READER_SELECTION_MULTIPLE))) {
		GPtrArray *uids;
		guint ii;

		uids = e_mail_reader_get_selected_uids_with_collapsed_threads (reader);

		for (ii = 0; uids && ii < uids->len && !(can_add && can_remove); ii++) {
			CamelFolder *real_folder = NULL;
			CamelStore *store;
			gchar *real_uid = NULL;

			if (!resolve_message (folder, g_ptr_array_index (uids, ii), &real_folder, &real_uid))
				continue;

			store = camel_folder_get_parent_store (real_folder);

			/* News and RSS accounts cannot have a Blacklisted folder */
			if (store && (camel_store_get_flags (store) & CAMEL_STORE_CAN_EDIT_FOLDERS)) {
				if (is_blacklist_folder (real_folder) || get_keyword (real_folder, real_uid))
					can_remove = TRUE;
				else
					can_add = TRUE;
			}

			g_clear_object (&real_folder);
			g_free (real_uid);
		}

		g_clear_pointer (&uids, g_ptr_array_unref);
	}

	g_clear_object (&folder);

	add_action = e_ui_manager_get_action (ui_manager, "blacklist-mail-add");
	remove_action = e_ui_manager_get_action (ui_manager, "blacklist-mail-remove");

	e_ui_action_set_sensitive (add_action, can_add);
	e_ui_action_set_visible (add_action, can_add);
	e_ui_action_set_sensitive (remove_action, can_remove);
	e_ui_action_set_visible (remove_action, can_remove);
}

static void
setup_actions (EMailReader *reader,
	       EUIManager *ui_manager)
{
	static const gchar *eui =
		"<eui>"
		  "<menu id='mail-message-popup'>"
		    "<separator/>"
		    "<item action='blacklist-mail-add'/>"
		    "<item action='blacklist-mail-remove'/>"
		  "</menu>"
		  "<menu id='mail-preview-popup'>"
		    "<placeholder id='mail-preview-popup-actions'>"
		      "<item action='blacklist-mail-add'/>"
		      "<item action='blacklist-mail-remove'/>"
		    "</placeholder>"
		  "</menu>"
		"</eui>";

	static const EUIActionEntry entries[] = {
		{ "blacklist-mail-add",
		  "action-unavailable-symbolic",
		  "Mark as _Blacklisted",
		  NULL,
		  "Move the selected messages to the Blacklisted folder, together with new messages from their senders",
		  action_blacklist_add_cb, NULL, NULL, NULL },

		{ "blacklist-mail-remove",
		  "edit-undo-symbolic",
		  "Remove from _Blacklist",
		  NULL,
		  "Move the selected messages back to the Inbox and stop blocking their senders",
		  action_blacklist_remove_cb, NULL, NULL, NULL }
	};

	e_ui_manager_add_actions_with_eui_data (ui_manager, "blacklist-mail", NULL,
		entries, G_N_ELEMENTS (entries), reader, eui);

	g_signal_connect_object (reader, "update-actions",
		G_CALLBACK (update_actions_cb), ui_manager, 0);
}

gboolean
blacklist_mail_shell_view_init (EUIManager *ui_manager,
				EShellView *shell_view)
{
	EMailView *mail_view = NULL;

	g_object_get (e_shell_view_get_shell_content (shell_view), "mail-view", &mail_view, NULL);

	if (mail_view) {
		setup_actions (E_MAIL_READER (mail_view), ui_manager);
		g_object_unref (mail_view);
	}

	return TRUE;
}

gboolean
blacklist_mail_browser_init (EUIManager *ui_manager,
			     EMailBrowser *browser)
{
	setup_actions (E_MAIL_READER (browser), ui_manager);

	return TRUE;
}

gint
e_plugin_lib_enable (EPlugin *ep,
		     gint enable)
{
	return 0;
}
