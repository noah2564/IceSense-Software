# Login template (PHP + SQLite or MySQL)

Reusable login system with two auth methods you can toggle per project:

- **Users** — username + password (bcrypt), ranked levels + custom groups
- **Kiosks** — long random tokens for devices (info screens, terminals), stored hashed

People can be asked for a second factor — a numeric code emailed to them —
and new accounts can be welcomed by email. Both are off-by-safe on a fresh
copy: mail is written to disk until you point it at a real server.

Everything is kept in one database — users, kiosk tokens, one-time codes,
trusted devices, and a full auth log (logins, failures, emails sent, admin
actions) — on **SQLite** (one file, created automatically, nothing to install)
or on **MySQL / MariaDB**, switched with a single setting. The tables are
created on first run either way, and every page, API and CLI command behaves
identically on both.

No dependencies — plain PHP 8.1+, HTML, CSS, JS.

The UI has light and dark themes with a switcher on every page (a sun /
moon line icon). The choice is saved per browser; until the user picks one, the
system preference decides. Rebrand or retheme by editing the token blocks
at the top of `assets/style.css`.

## Reusing in a new project

1. Copy this folder, delete `data/auth.sqlite*` if present (on MySQL, start
   from an empty database instead).
2. Edit **`config.php`** — the only file you need to touch:
   - `AUTH_ENABLE_USERS` / `AUTH_ENABLE_KIOSKS` / `AUTH_ENABLE_API_TOKENS` —
     pick what the project needs (API tokens: see below)
   - `SETUP_KEY` — set a long random key before the site goes on a public
     server (see "Public install")
   - `APP_NAME`, `REDIRECT_USER` / `REDIRECT_KIOSK`
   - `AUTH_DB_DRIVER` — `'sqlite'` (default, nothing to set up) or `'mysql'`,
     then either `AUTH_DB_PATH` or the `AUTH_DB_*` connection settings (see below)
   - `MAIL_TRANSPORT` + `MAIL_FROM` if the project sends mail, and
     `TWOFA_MODE` if you want the emailed sign-in codes (see below).
     Left alone, mail is written to `data/mail/` instead of being sent, and
     two-step sign-in is there for anyone who switches it on.
3. Open the site and log in with the default account **admin / admin**
   (seeded automatically when the database is first created). Change the
   password right away — the UI shows a warning until you do.
   With a `SETUP_KEY`, nothing is seeded: the site opens `setup.php`, which
   asks for the key and creates the first admin.
   If you ever delete all users, `setup.php` reappears and recreates an admin.
4. Protect your own pages:

```php
require_once __DIR__ . '/lib/auth.php';
$auth = require_login();               // any session (user or kiosk)
$auth = require_login(['user']);       // people only
$auth = require_login(['kiosk']);      // kiosks only
$auth = require_role('editor');        // that level in AUTH_ROLES and above
$auth = require_admin();               // rank >= AUTH_ADMIN_MIN_RANK
$auth = require_group('warehouse');    // members of that group
$auth = require_group(['a', 'b']);     // members of at least one
```

`$auth` is `['type' => 'user', 'id', 'username', 'display_name', 'role', 'rank',
'groups' => ['warehouse', …], …]` or `['type' => 'kiosk', 'id', 'label', 'role',
'rank', 'groups' => [], …]`.

`dashboard.php` is a placeholder — replace it with your app (or point the
redirects in `config.php` somewhere else).

### Kiosk-only projects

Set `AUTH_ENABLE_USERS = false`. The login page then shows only the token
form, plus a small **"Admin sign-in"** link — admin accounts can always log in
with a password so you can manage tokens. Non-admin users are rejected.

### User-only projects

Set `AUTH_ENABLE_KIOSKS = false`. The token form disappears and the kiosk API
rejects token logins.

## User levels (roles)

Every account has exactly one level, and levels are **ranked** — a higher rank
can do everything the levels below it can. They live in one place,
`AUTH_ROLES` in `config.php`:

```php
const AUTH_ROLES = [
    //  key       => [rank, label shown in the UI]
    'viewer'      => [10,  'Viewer'],
    'user'        => [20,  'User'],
    'editor'      => [40,  'Editor'],
    'manager'     => [60,  'Manager'],
    'admin'       => [100, 'Administrator'],
];
const AUTH_DEFAULT_ROLE   = 'user';   // level new accounts get
const AUTH_ADMIN_MIN_RANK = 100;      // rank the admin panel needs
const KIOSK_ROLE          = 'viewer'; // what a kiosk session counts as
```

Rename them, delete the ones you don't need, add your own — the admin panel,
the CLI and every guard read this list. Leave gaps between the ranks (10, 20,
30 …) so you can slot a level in later without renumbering.

Guard by **level**, never by name:

```php
$auth = require_role('editor');    // editor and everything above it
if (has_role('manager')) { … }     // same check without redirecting
if (is_admin()) { … }              // reaches the admin panel
echo role_label($auth['role']);    // 'Editor'
```

Two rules keep the hierarchy honest, and they are what make it safe to lower
`AUTH_ADMIN_MIN_RANK` so managers can use the admin panel:

- nobody can grant a level above their own, so no self-promotion;
- nobody can edit, disable, delete, re-password or re-group an account that
  outranks them — those rows are read-only in the panel and rejected by the API.

Accounts whose level is no longer in `AUTH_ROLES` (you deleted it) keep working
at rank 0: they can sign in and see anything guarded only by `require_login()`.

## Groups

Groups are the flat, per-project tags — `warehouse`, `night-shift`, `beta`. A
user can be in **any number** of them, and they are created at runtime in the
admin panel or the CLI, not in config. Level and group answer different
questions: the level is *how much* an account may do, the group is *which part
of the app* it belongs to.

```php
$auth = require_group('warehouse');             // must be in it
$auth = require_group(['warehouse', 'office']); // at least one of them
if (in_group('beta'))            { … }
if (in_any_group(['a', 'b']))    { … }
if (in_all_groups(['a', 'b']))   { … }
```

Each group carries its own display details — machine `name`, human `label`,
`description` and a badge `color` — so showing one anywhere is a one-liner:

```php
foreach (current_groups() as $g) {     // the signed-in user's groups, full rows
    echo group_badge($g);              // <span class="badge group g-blue">Warehouse</span>
    echo $g['description'];
}

echo group_badges(user_groups($userId));   // all of someone's, as badges

$g = group_get('warehouse');           // one group + its member_count
echo group_title($g), $g['description'];
foreach (group_members($g) as $m) {     // the people in it, with level + status
    echo $m['username'], role_label($m['role']);
}

group_list();          // every group, each with member_count
group_list(true);      // …with its members attached under ['members']
groups_by_user();      // [user_id => [group rows]] — one query for a whole table
```

`$auth['groups']` holds just the names, refreshed on every request, which is
what `in_group()` checks; the functions above hit the database when you want
the full details. Set `AUTH_ENABLE_GROUPS = false` to hide groups everywhere —
`in_group()` then simply returns false.

## Email

Two things send mail: the sign-in codes below, and the welcome message a new
account gets. One setting decides how a message leaves the machine:

| `MAIL_TRANSPORT` | What happens |
|---|---|
| `'log'` | **Default.** Each message is written to `MAIL_LOG_DIR` (`data/mail/`) as an `.eml` file and nothing is sent. A fresh copy can never email a stranger by accident, and you can read exactly what your users would get — open the file in Mail, Thunderbird, or a text editor. Two-step sign-in works fully: the code is in the file. |
| `'smtp'` | Talks to an SMTP server directly — `SMTP_HOST`, `SMTP_PORT`, `SMTP_SECURITY` (`tls` for 587, `ssl` for 465, `none`), `SMTP_USER`, `SMTP_PASS`. No library needed. |
| `'php'` | Hands the message to PHP's `mail()`. Fine on a server that already relays mail; from a home or XAMPP machine it usually lands in spam. |
| `'none'` | No outgoing mail. Two-step sign-in and the welcome mail switch themselves off with it, and the email fields disappear from the UI. |

Set `MAIL_FROM` (and `MAIL_FROM_NAME`, `MAIL_REPLY_TO`) to an address your
server is allowed to send as. Set `APP_URL` if you send mail from the CLI or
cron — without a request to look at, links are otherwise left out.

Prove it works before trusting it: **Admin panel → Email → Send test email**,
or

```sh
php manage.php mail-test you@example.com
```

Both write an `email_sent` or `email_fail` line to the auth log, with the
reason the server gave when it failed. Filter the log by **Email & 2FA** to
see them.

Sending happens inside the request, so a dead SMTP server makes a login wait
up to `SMTP_TIMEOUT` (10s) before failing. Keep that in mind on a slow relay.

### Writing your own messages

`send_welcome_mail()`, `send_twofa_mail()` and friends at the bottom of
`lib/mail.php` are ordinary functions — edit the wording there. They all go
through:

```php
[$ok, $err] = mail_send($to, $subject, $html, $text, 'what the log calls it');
$html = mail_layout('Heading', '<p>Body…</p>');   // the shared, client-safe shell
```

Pass that last argument for anything whose subject carries a secret: a
sign-in code goes in the subject line (so it shows up in a phone
notification), and the audit log must not repeat it.

## Two-step sign-in (2FA by email)

With it on, the password is only step one: the account gets a numeric code by
email and has to type it in. **No session exists until the code is accepted**,
so a stolen password on its own opens nothing.

`TWOFA_MODE` in `config.php`:

- **`'off'`** — no second step; the switch disappears from `account.php`.
- **`'optional'`** (default) — each user turns it on for themselves, once
  they have confirmed an email address.
- **`'required'`** — everyone with an address on file gets it, and the switch
  disappears. Accounts *without* an address can still sign in — otherwise the
  seeded admin would be locked out of a fresh install — and are nagged to add
  one. The moment an address is saved, the next login asks for a code.

Tuning: `TWOFA_CODE_LENGTH` (6), `TWOFA_CODE_TTL` (10 min), `TWOFA_MAX_ATTEMPTS`
(5 wrong guesses and the code dies), `TWOFA_RESEND_COOLDOWN` (60s between
"send a new code"), `TWOFA_TRUST_DEVICE_DAYS`.

How a code is protected: stored as a bcrypt hash (never in plaintext, never in
the log), single-use, expiring, replaced rather than added to when a new one is
sent, and killed after `TWOFA_MAX_ATTEMPTS` wrong guesses. The IP rate limiter
from the password step still applies.

### "Don't ask on this device"

Ticking that box at the code step stores a random token in its own cookie and
its hash in `trusted_devices`, and that browser skips the code for
`TWOFA_TRUST_DEVICE_DAYS` (0 disables the option). Users see their trusted
devices on `account.php` and can drop them all with one button. **Sign out
everywhere** — from the admin panel, the CLI, or a password change — drops
them too, so it really does mean everywhere.

### Nobody is ever locked out for good

An address with a typo in it, or a mail server that stops relaying, would
otherwise strand an account. The way back in, from the terminal:

```sh
php manage.php twofa alice off          # stop asking this account for codes
php manage.php set-email alice -        # or remove the address entirely
```

An admin can do the same from the users table (**2FA off**, and the **Email**
button). In `'required'` mode, turning the switch off is not enough on its
own — remove the address too, or the next login asks again. The panel says so
when you press it.

### Address confirmation

An address only becomes a second factor once its owner has proved they can
read it: `account.php` mails a code to the new address and swaps it in when
that code comes back. Until then it shows as **unconfirmed**, and 2FA cannot
be switched on with it.

Changing an address asks for the account password, and the *old* address is
told about the change — that notice is the only warning a real owner would get
if someone else moved their sign-in codes. Addresses an admin types in are
unconfirmed by design.

## Welcome email

`WELCOME_EMAIL = true` sends a new account a message with the app name, their
username, their level, and a link to the login page. It goes out when an
account is created **with an address**, and the checkbox next to the create
form decides whether to send it that time.

Send it again at any point — after fixing a typo in the address, say:

```sh
php manage.php welcome alice
```

or tick **Send the welcome email now** in the admin panel's **Email** dialog.

The first password is deliberately **not** in that email: mail is rarely
encrypted the whole way and it sits in a mailbox for years, so the message
says the password will come separately. Projects that would rather trade that
away can set `WELCOME_EMAIL_INCLUDE_PASSWORD = true`, and passwords an admin
typed are then included.

## Running locally

```sh
# Quick test (from this folder):
php -S localhost:8000

# Or on this Mac: copy the folder into /Applications/XAMPP/xamppfiles/htdocs/
```

## Kiosk logins

Create tokens in the admin panel (or CLI). The plaintext token (`KT-…`) is
shown **once**; only its SHA-256 hash is stored. Options per token: label,
optional expiry, rotate, revoke/re-enable/delete.

Devices can log in two ways:

- Paste the token into the **Kiosk** form on the login page.
- Open `index.php?token=KT-…` directly (if `KIOSK_ALLOW_URL_LOGIN` is on) —
  ideal as an autostart/bookmark URL. The admin panel shows that ready-made
  link next to a new token with a **Copy link** button (the CLI prints it too),
  so you can paste it straight into the device. Note the token then sits in
  that device's URL bar and browser history, so use it on trusted devices only.

Kiosk sessions last `KIOSK_SESSION_LIFETIME` (default 30 days) with a
persistent cookie; the URL login also covers reboots.

### Rotating a token

**Rotate** gives a token a new secret while keeping its row: same label, same
expiry, same status, same id, same history in the log. The old `KT-…` stops
working immediately, and the new one is revealed once, exactly like a new
token. Use it when a token has leaked, when a device changes hands, or on a
schedule — it beats delete-and-recreate, which loses the label's history.

By default rotating also signs out the devices that are still running on the
old secret, so a leaked token is gone everywhere. When you would rather swap
the secret now and visit the screens later — they keep working on the session
they already have until then — keep the sessions instead:

```sh
php manage.php rotate-token 3                # new token, devices signed out
php manage.php rotate-token 3 keep-sessions  # new token, screens stay signed in
```

In the admin panel the **Rotate** button always signs the devices out; the API
action behind it (`token_rotate`) takes `sign_out=0` for the other case. Both
land in the auth log as `token_rotate`, and the token list shows a **Rotated**
column.

## API tokens

For devices, scripts and other servers that call **your own endpoints** —
a sensor posting readings, a cron job pulling a report. Turn them on with
`AUTH_ENABLE_API_TOKENS = true`.

They share the token table and the admin panel with kiosk tokens, but they are
a different kind of credential:

| | Kiosk token (`KT-…`) | API token (`AT-…`) |
|---|---|---|
| Used for | signing a screen into the UI | authenticating requests to API endpoints |
| How it is sent | login form or `index.php?token=` once, then a cookie | on **every** request, in a header |
| Session / cookie | yes, `KIOSK_SESSION_LIFETIME` | none |
| Can open the web UI | yes | **never** — the login form and session checks refuse it |

So a token read out of a device's flash can do exactly what your endpoints
allow and nothing more. Create one in the admin panel (**Type: API**) or
with `php manage.php create-token "Sensor 1" api`. The plaintext is shown
once, with a ready-made curl command to test it.

### Protecting an endpoint

```php
<?php
define('AUTH_NO_SESSION', true);          // before the require: no session, no cookie
require_once __DIR__ . '/../lib/auth.php';

$api = require_api_token();               // ['type' => 'api', 'id' => 3, 'label' => 'Sensor 1']

$body = json_decode(file_get_contents('php://input'), true);
// ... store it, tagged with $api['id'] / $api['label'] ...
json_out(['ok' => true]);
```

`require_api_token()` answers with a JSON error and stops when the request is
not allowed: 401 (no token, unknown, revoked, expired, or a kiosk token) with a
`WWW-Authenticate: Bearer` header, 403 when API tokens are switched off or
`FORCE_HTTPS` is on and the request came over plain http (a redirect would turn
a device's POST into a GET), 429 when the token is not valid and that IP is
rate-limited. A valid token is always accepted, even from a rate-limited IP, so
devices behind one NAT are not locked out by a neighbour's mistakes.
`api/ping.php` is the smallest working example and doubles as a connection
test:

```sh
curl -H "Authorization: Bearer AT-…" https://example.com/app/api/ping.php
# {"ok":true,"token":"Sensor 1","server_time":"2026-12-13T10:15:30Z"}
```

### Sending the token

Clients send `Authorization: Bearer AT-…`. Some shared hosts (Apache with PHP
running as CGI/FastCGI) drop the `Authorization` header before PHP sees it.
Two ways round it, use either:

- send the token in the fallback header instead (or as well):
  `X-Api-Token: AT-…` (the name is `API_TOKEN_HEADER` in `config.php`);
- or add this to the project's `.htaccess`, which hands the header to PHP:

  ```apache
  <IfModule mod_rewrite.c>
      RewriteEngine On
      RewriteCond %{HTTP:Authorization} .
      RewriteRule .* - [E=HTTP_AUTHORIZATION:%{HTTP:Authorization}]
  </IfModule>
  ```

When no token arrives at all, the 401 says so, which is how you spot a host
that strips the header.

### Logging and limits

Failed API calls are logged as `login_fail` with type `api` (filter **API** in
the auth log) and count towards the same per-IP limit as failed logins (a
device that keeps retrying with a revoked token can therefore lock the web login
of its IP for a while: retry at most every few minutes).
Successful calls are **not** logged — a device reporting every 30 seconds
would bury everything else — but the token list shows when and from which IP
each token was last used (updated at most once a minute). Rotate, revoke and
expire API tokens exactly like kiosk tokens; a rotation keeps the token's id,
so anything your app keyed on that id survives it.

## Public install / `SETUP_KEY`

A fresh database normally gets **admin / admin**. That is harmless on your
own machine, but on a public server whoever finds the site first could sign
in with it. Set `SETUP_KEY` in `config.php` to a long random string before the
first visit (`php -r 'echo bin2hex(random_bytes(16));'` makes one):

- no account is seeded when the database is created;
- every page sends you to `setup.php`, which asks for the key, then a
  username and password, and signs that first admin in;
- wrong keys are logged and count towards the per-IP rate limit;
- once any account exists the key is no longer used for anything.

Keep the real key out of version control — read it from the environment
(`define('SETUP_KEY', getenv('MYAPP_SETUP_KEY') ?: '');`) or from a
git-ignored file that `config.php` includes.

## Saved passwords & auto sign-in

The login form works with browser password managers:

- After a successful login, Chrome/Edge explicitly ask to save the password
  (Credential Management API) and update it when it changes.
- On the next visit, a saved credential signs the user in automatically
  (silently if the browser allows it, otherwise via the account picker).
  After a logout this is suppressed, so logging out sticks.
- Firefox/Safari use their own heuristics, which this form satisfies
  (`autocomplete` attributes + navigation after login), so save + autofill
  work there too.

Note: the Credential Management API needs a secure context — HTTPS or
`localhost`. On plain `http://` LAN addresses the form still works and
browsers may still offer to save, but auto sign-in won't.

## My account (`account.php`)

Every signed-in user can change their **own** password (current password
required) and their display name — no admin needed. Changing a password
optionally signs that account out of all its other devices, leaving the
current one alone.

They also manage their own email address (confirmed with a code, password
required to change it), switch two-step sign-in on and off in `'optional'`
mode, and see — and forget — the devices that skip the code.

## Admin panel (`admin.php`)

Requires an admin account.

- **Users** — create, move between levels with the dropdown (only levels at or
  below your own are selectable), edit group membership with the **Edit**
  button, set a password, set or clear an email address (with the option to
  send the welcome mail then and there), turn a stuck account's two-step
  sign-in off, sign someone out of every device, disable, delete.
  Accounts above your own level show as *above your level* and are read-only.
  The **Email** column shows each address, whether its owner has confirmed it,
  and a **2FA** badge when that account signs in with a code.
- **Groups** — create, rename, describe, recolour and delete groups; each row
  expands to list its members with their level and status.
- **Tokens** — kiosk and API tokens: create (type, optional expiry), rotate,
  revoke, re-enable, delete; shows last use and last IP. A new or rotated token
  is revealed once, with copy buttons for the token itself and for its
  auto-login link (kiosk) or a curl test command (API).
- **Email** — how mail leaves this machine, whether two-step sign-in is on,
  and a **send test email** box to prove the settings before you rely on them.
- **Auth log** — filter (all / users / kiosks / admin actions / email & 2FA /
  failures),
  full-text search across user, IP, event and details, paging, and CSV export
  that honours the current filter and search.

Guards stop you locking yourself out: you cannot demote, disable or delete
your own account, and the last remaining account that can still reach the admin
panel cannot be demoted, disabled or deleted either — whichever level that is.

### Revocation is immediate

Every request revalidates the session against the database, so disabling a
user, revoking a kiosk token, changing a role or signing someone out takes
effect on their **very next page load** — not whenever their session happens
to expire. Deleting a user or token ends its sessions too.

## CLI (`manage.php`)

Same abilities from the terminal — handy before the first admin exists:

```sh
php manage.php create-user alice editor alice@example.com   # prompts for password
php manage.php passwd alice              # reset a password
php manage.php set-role alice manager    # move between levels
php manage.php list-roles                # the levels from config.php
php manage.php logout-everywhere alice   # end all of that user's sessions

php manage.php create-group warehouse "Ships the orders"
php manage.php add-to-group alice warehouse
php manage.php remove-from-group alice warehouse
php manage.php group warehouse           # its details + members
php manage.php user-groups alice
php manage.php list-groups

php manage.php set-email alice alice@example.com
php manage.php welcome alice             # (re)send the welcome email
php manage.php twofa alice on            # or off — the rescue switch
php manage.php forget-devices alice      # ask for a code on every device again
php manage.php mail-test you@example.com # prove the mail settings work

php manage.php create-token "Lobby kiosk" 90
php manage.php create-token "Sensor 1" api   # an API token (AUTH_ENABLE_API_TOKENS)
php manage.php rotate-token 3            # new secret, same label, kind and expiry
php manage.php list-tokens               # with kind, last used, last IP, last rotated
php manage.php list-users                # with level and groups
php manage.php log 100
php manage.php help                      # full command list
```

## Database schema

| Table | Contents |
|---|---|
| `users` | `username` (unique, case-insensitive), `password_hash` (bcrypt), `display_name`, `role` (a key from `AUTH_ROLES`), `is_active`, `session_epoch`, `must_change_password`, `email`, `email_verified_at`, `twofa_enabled`, timestamps |
| `user_groups` | the groups themselves: `name` (unique, used in code), `label`, `description`, `color`, `created_at` |
| `group_members` | user ↔ group, `PRIMARY KEY (user_id, group_id)`, both sides `ON DELETE CASCADE` — deleting a user or a group cleans up its memberships, never the accounts |
| `kiosk_tokens` | `label`, `token_hash` (sha256), `kind` (`kiosk` or `api`), `is_active`, `session_epoch` (bumped by a rotation to sign out the old devices), `expires_at` (nullable), `last_used_ip`, timestamps incl. `rotated_at` |
| `email_codes` | one-time codes: `user_id`, `purpose` (`twofa` / `email_verify`), `code_hash` (bcrypt), the address it went to, `attempts`, `expires_at`, `consumed_at`. `ON DELETE CASCADE` |
| `trusted_devices` | browsers allowed to skip the code: `user_id`, `token_hash` (sha256 of the cookie), `label`, `expires_at`. `ON DELETE CASCADE` |
| `auth_log` | `created_at` (UTC), `event`, `auth_type`, `subject`, `ip`, `user_agent`, `details` |

The schema is written once, in `lib/db.php`, in a small neutral dialect
(`{PK}`, `{S:64}`, `{DT}`, `{NOW}` …) that `db_ddl()` translates for whichever
driver is in use — so there is one definition to read and no two versions to
keep in step. On SQLite it becomes `INTEGER PRIMARY KEY AUTOINCREMENT` and
`TEXT`; on MySQL, `INT UNSIGNED AUTO_INCREMENT`, `VARCHAR(n)` and `DATETIME`
in InnoDB tables with `utf8mb4_unicode_ci`. The two runtime differences live
behind `sql_now()` and `sql_insert_ignore()`.

Free text that a person types (display names, group labels and descriptions,
log details) is trimmed to its column width by `sql_fit()` before it is
written: SQLite would take any length, MySQL refuses an over-long value
outright, and a clipped label beats a failed save.

`session_epoch` is what makes "sign out everywhere" instant: each session
remembers the epoch it was issued under, and bumping the column invalidates
every session of that user at once.

Log events: `login_ok`, `login_fail`, `logout`, `session_revoked`, `setup`,
`user_create`, `user_enable/disable/delete`, `user_set_role`, `user_set_groups`,
`group_create/update/delete`,
`user_logout_all`, `password_reset`, `password_change`,
`password_change_fail`, `display_name_change`, `token_create`,
`token_enable/revoke/delete`, `log_export`, `email_sent`, `email_fail`,
`email_set`, `email_removed`, `email_change_start`, `email_verified`,
`email_verify_fail`, `twofa_sent`, `twofa_fail`, `twofa_send_fail`,
`twofa_enable`, `twofa_disable`, `twofa_devices_forgotten`. Entries older than
`LOG_RETENTION_DAYS` are purged automatically (0 = keep forever).

All timestamps are stored and displayed in UTC.

Columns and tables added after a project has gone live are applied
automatically on the next run by `db_migrate()` in `lib/db.php`, on either
driver, so an existing database keeps working after you update the template —
an older database
gains the two group tables and the email/2FA columns on first load, its
`user` / `admin` roles land on the matching levels unchanged, and every
existing account starts with no address (so nobody is suddenly asked for a
code they cannot receive).

Updating an existing project also means copying the new **Email**,
**Two-factor**, **Welcome email**, **API tokens** (`AUTH_ENABLE_API_TOKENS`,
`API_TOKEN_HEADER`) and **First run** (`SETUP_KEY`) blocks from this template's `config.php`
into yours — the code reads those constants and PHP has no default for a
constant that was never defined.

## Choosing a database

`AUTH_DB_DRIVER` in `config.php` picks one. The tables are created on first
run either way, and nothing else in the app changes.

| | `'sqlite'` | `'mysql'` |
| --- | --- | --- |
| Setup | none — the file appears on first run | create the database and a user first |
| Good for | one web server: kiosk boards, internal tools, small sites | a server you already run, several web servers on one login database, MySQL backup/replication tooling |
| Backup | copy the file | `mysqldump` |
| Needs | nothing | a MySQL 5.7+ / MariaDB 10.2+ server and `pdo_mysql` |

The setting picks the database; it does not move the data. Switching an
existing project means recreating the accounts on the other side.

### SQLite: where the file lives

One setting, `AUTH_DB_PATH` in `config.php`. The file and any missing folder
on its path are created on first run; the nearest existing parent folder must
be writable by the web-server user.

`__DIR__` is the project folder (the one holding `config.php`); `dirname()`
walks upwards from it:

| Expression | Folder | Example |
| --- | --- | --- |
| `__DIR__` | the project folder | `.../htdocs/myproject` |
| `dirname(__DIR__)` | the folder containing the project | `.../htdocs` |
| `dirname(__DIR__, 2)` | two levels up | `.../xamppfiles` |

```php
// Default — inside the project, travels with the folder.
define('AUTH_DB_PATH', __DIR__ . '/data/auth.sqlite');

// One level up, beside the project folder.
define('AUTH_DB_PATH', dirname(__DIR__) . '/myproject-data/auth.sqlite');

// Two levels up — e.g. project in xamppfiles/htdocs/myproject,
// database in xamppfiles/appdata, outside the web root.
define('AUTH_DB_PATH', dirname(__DIR__, 2) . '/appdata/auth.sqlite');

// Absolute path, independent of where the code sits.
define('AUTH_DB_PATH', '/Applications/XAMPP/xamppfiles/appdata/auth.sqlite');

// Per-machine override via env var (Apache: SetEnv AUTH_DB_PATH ...).
define('AUTH_DB_PATH', getenv('AUTH_DB_PATH') ?: __DIR__ . '/data/auth.sqlite');
```

Keeping the database outside the web root removes any need for the
`data/.htaccess` guard, and several projects can share one login database by
pointing their `AUTH_DB_PATH` at the same file.

### MySQL / MariaDB: connecting

The app creates its tables but never the database itself, so make that once
by hand:

```sql
CREATE DATABASE myapp CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
CREATE USER 'myapp'@'localhost' IDENTIFIED BY 'a long random password';
GRANT ALL ON myapp.* TO 'myapp'@'localhost';
```

`ALL` on that one database is what the first run needs (`CREATE TABLE`,
`CREATE INDEX`, and `ALTER` for later template updates). Narrowing it
afterwards to `SELECT, INSERT, UPDATE, DELETE` also works — until an update
adds a column and `db_migrate()` wants `ALTER` back.

Then in `config.php`:

```php
const AUTH_DB_DRIVER  = 'mysql';
const AUTH_DB_HOST    = '127.0.0.1';   // '127.0.0.1' forces TCP; 'localhost' may mean the socket
const AUTH_DB_PORT    = 3306;
const AUTH_DB_NAME    = 'myapp';
const AUTH_DB_USER    = 'myapp';
const AUTH_DB_PASS    = '';
const AUTH_DB_SOCKET  = '';            // set this to connect over a Unix socket instead
```

Keep real credentials out of version control — either ignore `config.php` or
read them from the environment:

```php
define('AUTH_DB_PASS', getenv('MYAPP_DB_PASS') ?: '');
```

Notes:

- The connection sets `time_zone = '+00:00'`, so the UTC timestamps the app
  stores read back the same as they do on SQLite whatever zone the server
  runs in. Don't remove it.
- Prepared statements are real, not emulated (`ATTR_EMULATE_PREPARES = false`),
  which is what lets `LIMIT ?` in the log pager bind as an integer.
- On XAMPP for macOS the server is MariaDB under
  `/Applications/XAMPP/xamppfiles`, and its socket is
  `/Applications/XAMPP/xamppfiles/var/mysql/mysql.sock`.
- A wrong password, a stopped server or a database that was never created all
  surface as one plain message naming the database and user, rather than a raw
  driver error on the login page.
- Several projects can share one login database by giving them the same
  `AUTH_DB_NAME`. Projects that must stay separate need a database each.

## Security notes

- A default **admin / admin** account is seeded when the DB is created —
  change its password before going live (the UI nags until you do), or set
  `SETUP_KEY` so nothing is seeded and only the key holder creates the first
  admin (do that on any public server).
- Passwords: `password_hash()` bcrypt; automatic rehash on algorithm changes.
  Changing or resetting a password signs that account out everywhere.
- Tokens: 160-bit random, stored as SHA-256 hashes, shown once. API tokens
  never open a session, and kiosk tokens never pass an API check.
- Sessions: httponly + SameSite=Lax cookies, ID regenerated on login,
  server-side expiry, and revalidated against the DB on every request so
  revocation is immediate. `secure` flag is set automatically on HTTPS.
- CSRF tokens on all state-changing endpoints.
- Rate limiting: failed logins are counted **per IP** and blocked after
  `RATE_LIMIT_MAX_FAILS` within `RATE_LIMIT_WINDOW`. Counting restarts after
  a successful login from that IP. There is deliberately **no per-username
  lockout** — that would let anyone lock a user out of their own account by
  failing logins against their username. Repeated failures against one
  username get a small delay instead, which slows guessing without ever
  locking the owner out.
- Security headers on every page: `X-Frame-Options: DENY` (clickjacking),
  `nosniff`, `Referrer-Policy`, and a same-origin CSP. Turn off with
  `SECURITY_HEADERS = false` if the app must be framed or load remote assets.
- `FORCE_HTTPS = true` redirects http→https and adds HSTS. Leave it off for
  local XAMPP work.
- Behind a reverse proxy, set `TRUST_PROXY = true` so `X-Forwarded-For` and
  `X-Forwarded-Proto` are honoured. Leave it **false** otherwise — those
  headers are forgeable when nothing strips them, which would let a client
  spoof its IP past the rate limiter.
- All queries use prepared statements; all output is escaped.
- On SQLite, `data/.htaccess` blocks DB downloads under Apache. On
  nginx/Caddy, deny access to `/data/` yourself or move `AUTH_DB_PATH`
  outside the web root. On MySQL the database is not in the web root at all,
  but its password now sits in `config.php` — keep that out of version
  control, or read it from the environment.

- Two-step codes: bcrypt-hashed, single-use, expiring, attempt-capped, and
  never written to the audit log. Weakening an account — moving where the
  codes go, switching the second step off — asks for the password again, so a
  borrowed session is not enough on its own. The previous address is notified
  when the address changes.
- Mail headers are built from validated addresses only, and any CR/LF in a
  name or subject is stripped, so nothing can inject its own headers.

Not included, by design: email-based password reset. An admin resets
passwords instead — but now that `lib/mail.php` exists, a reset flow is a
short hop from the code-checking helpers in `lib/twofa.php` if you want one.

## File map

```
config.php           ← per-project settings (the only file you edit)
index.php            login page (user/kiosk tabs adapt to config)
setup.php            first-run wizard (asks for SETUP_KEY if set); recreates an admin if all users are deleted
dashboard.php        example protected page — replace with your app
account.php          self-service: password, display name, email, 2FA, devices
admin.php            admin panel (users, levels, groups, tokens, log)
logout.php
manage.php           CLI management tool
api/auth.php         JSON: user_login, kiosk_login, twofa_verify/resend/cancel
api/account.php      JSON: own password / display name / email / 2FA
api/admin.php        JSON: admin actions
api/log_export.php   CSV download of the auth log
api/ping.php         API-token example endpoint + connection test
lib/db.php           PDO for SQLite + MySQL, schema bootstrap + migrations
lib/auth.php         sessions, revalidation, logins, guards, rate limit, logging
lib/mail.php         SMTP / mail() / .eml-to-disk transports + the messages
lib/twofa.php        one-time codes, the pending login, trusted devices
lib/roles.php        ranked levels: ranks, labels, who counts as admin
lib/groups.php       groups: CRUD, membership, and the display helpers
lib/log.php          auth-log filtering, search, pagination
lib/helpers.php      escaping, JSON, CSRF, client info, security headers
assets/              style.css, theme.js, login.js, account.js, admin.js
data/                auth.sqlite (SQLite only, auto-created), mail/*.eml in
                     'log' mode, and an .htaccess that denies the lot
```
