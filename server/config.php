<?php
/**
 * ============================================================
 *  ICESENSE DATA SERVER — CONFIGURATION
 *  Built on the loginpage template (auth reference: AUTH_README.md).
 *  Per-server values (SETUP_KEY, DATA_DIR) live in config.local.php,
 *  which is not in git: copy config.local.example.php on the host.
 * ============================================================
 */

/* ---- Per-server settings (config.local.php) ----------------- */

if (!is_file(__DIR__ . '/config.local.php')) {
    if (PHP_SAPI !== 'cli') { http_response_code(503); header('Content-Type: text/plain; charset=utf-8'); }
    exit("IceSense server is not configured yet: copy config.local.example.php to config.local.php "
       . "next to config.php and set SETUP_KEY in it.\n");
}
require __DIR__ . '/config.local.php';

// A public server must never seed admin/admin, so the key is required.
if (!defined('SETUP_KEY') || strlen((string)SETUP_KEY) < 12 || str_contains((string)SETUP_KEY, 'paste-')) {
    if (PHP_SAPI !== 'cli') { http_response_code(503); header('Content-Type: text/plain; charset=utf-8'); }
    exit("Set SETUP_KEY in config.local.php to a long random string (12+ characters).\n");
}

// Folder for both SQLite files (logins + readings). Best outside public_html.
defined('DATA_DIR')    || define('DATA_DIR', __DIR__ . '/data');
defined('FORCE_HTTPS') || define('FORCE_HTTPS', true);

/* ---- IceSense data ------------------------------------------ */

define('DATA_DB_PATH', DATA_DIR . '/icesense.sqlite');

const DATA_RETENTION_DAYS = 0;            // readings older than this are deleted; 0 = keep everything
const INGEST_MAX_ROWS     = 500;          // rows per upload request (more -> 413, the device splits)
const INGEST_MAX_BYTES    = 512 * 1024;   // body limit of api/ingest.php
const RELAY_MAX_BYTES     = 2 * 1024 * 1024;  // body limit of api/relay.php (one or more signed lines)
const RAW_RETENTION_DAYS  = 0;            // raw capture sessions whose last upload is older are deleted; 0 = keep
const RAW_MAX_BYTES       = 1024 * 1024;  // body limit of api/raw.php (the board sends <= 32 kB)
const ONLINE_AFTER_S      = 120;          // a device counts as online if it uploaded within this time
const CHART_MAX_POINTS    = 1500;         // the chart API averages into at most this many buckets
const STATE_CHANGES_MAX   = 5000;         // state changes returned per chart request

/* ---- Which login methods does this project need? ---------- */

// Username + password logins (people).
const AUTH_ENABLE_USERS = true;

// Token logins (kiosk devices, info screens, shared terminals).
const AUTH_ENABLE_KIOSKS = false;   // devices use API tokens, never a UI session

// Let kiosks log in just by opening:  index.php?token=KT-xxxxx
// Handy for autostart/bookmark URLs on kiosk devices.
// Note: the token then lives in that device's URL bar / history.
const KIOSK_ALLOW_URL_LOGIN = false;

// API tokens: secrets that devices, scripts and other servers send with every
// request to your own endpoints — no login form, no session, no cookie. They
// live in the same table and admin panel as kiosk tokens (start with AT-
// instead of KT-) but can never open the web UI, so a token taken from a
// device can only do what your API endpoints allow. Protect an endpoint with:
//
//     define('AUTH_NO_SESSION', true);          // before the require: no session
//     require_once __DIR__ . '/../lib/auth.php';
//     $api = require_api_token();               // JSON 401 unless a valid token came
//
// A client sends "Authorization: Bearer AT-…". Some shared hosts (Apache with
// PHP as CGI/FastCGI) drop that header before PHP sees it, so the header named
// below is accepted as well — or see the .htaccess note in README.md.
const AUTH_ENABLE_API_TOKENS = true;    // one token per IceSense board
const API_TOKEN_HEADER       = 'X-Api-Token';   // '' = accept only Authorization: Bearer

/* ---- User levels (roles) -----------------------------------
 *
 *  Every user account has exactly one role, and roles are *ranked*: a
 *  higher rank can do everything the levels below it can. Rename these,
 *  add your own or delete the ones this project doesn't need — the admin
 *  panel, the CLI and every guard read this one list.
 *
 *  Protect a page by the level it needs, never by a hard-coded name:
 *
 *      $auth = require_role('editor');   // editor and everything above
 *      $auth = require_admin();          // rank >= AUTH_ADMIN_MIN_RANK
 *      if (has_role('manager')) { ... }
 *
 *  Leave gaps between the ranks (10, 20, 30 …) so a new level can be
 *  slotted in later without renumbering the others. Accounts whose role
 *  is no longer in this list keep working but rank 0 — they can sign in
 *  and see anything guarded only by require_login().
 * ------------------------------------------------------------ */

const AUTH_ROLES = [
    //  key       => [rank, label shown in the UI]
    'viewer'      => [10,  'Viewer'],          // dashboard, export, import
    'admin'       => [100, 'Administrator'],   // + devices, tokens, users, log
];

// Role new accounts get when none is picked.
const AUTH_DEFAULT_ROLE = 'viewer';

// Minimum rank for the admin panel and every admin API action. Lower it
// (e.g. to 60) to let managers in; they still cannot hand out a role above
// their own, so they can never promote themselves.
const AUTH_ADMIN_MIN_RANK = 100;

// Level a kiosk session counts as, so require_role() works for screens too.
// A kiosk token is a shared device credential, so it never counts as admin
// however this is set.
const KIOSK_ROLE = 'viewer';

/* ---- Groups ------------------------------------------------
 *
 *  Groups are the flat, per-project tags — 'warehouse', 'night-shift',
 *  'beta'. They are created at runtime in the admin panel or the CLI, not
 *  here, and a user can be in as many as you like.
 *
 *  Role and group answer different questions: the role is *how much* an
 *  account may do, the group is *which part of the app* it belongs to.
 *
 *      $auth = require_group('warehouse');              // in that group
 *      $auth = require_group(['warehouse', 'office']);  // in at least one
 *      if (in_group('beta')) { ... }
 *
 *  Set this to false in projects that don't need groups: the admin panel
 *  and CLI hide them, and in_group() simply returns false everywhere.
 * ------------------------------------------------------------ */

const AUTH_ENABLE_GROUPS = false;

/* ---- Branding --------------------------------------------- */

const APP_NAME = 'IceSense';

/* ---- Redirects after a successful login ------------------- */

const REDIRECT_USER  = 'dashboard.php';
const REDIRECT_KIOSK = 'dashboard.php';

/* ---- Database ----------------------------------------------
 *
 *  The template works the same on either of two databases. Pick one here;
 *  every table it needs is created on first run whichever you choose.
 *
 *    'sqlite'  one file on disk, no server, nothing to install. The default,
 *              and the right answer for a single web server — which is what
 *              a kiosk board, an internal tool or a small site usually is.
 *    'mysql'   a MySQL or MariaDB server (XAMPP ships MariaDB). Worth the
 *              extra setup when the project already has one, when several
 *              web servers share one login database, or when you want the
 *              backup, replication and monitoring tooling that comes with it.
 *
 *  Nothing else in the app changes — the same pages, CLI and API run on both.
 *  Note that this picks the database, it does not move the data: switching an
 *  existing project means recreating the accounts on the other side.
 * ------------------------------------------------------------ */

const AUTH_DB_DRIVER = 'sqlite';        // 'sqlite' | 'mysql'

/* ---- SQLite: where the file lives  (AUTH_DB_DRIVER = 'sqlite') ----
 *
 *  AUTH_DB_PATH is the single setting that decides where the SQLite
 *  file lives. The file — and any missing folder along its path — is
 *  created automatically on first run; the nearest existing parent
 *  folder just has to be writable by the web-server user.
 *
 *  __DIR__ is always the folder holding this config.php, i.e. the
 *  project folder itself. Walk upwards with dirname():
 *
 *      __DIR__              .../htdocs/myproject   <- the project folder
 *      dirname(__DIR__)     .../htdocs             <- the folder containing it
 *      dirname(__DIR__, 2)  .../xamppfiles         <- two levels up
 *      dirname(__DIR__, 3)  .../                   <- three, and so on
 *
 *  Ready-made options — keep exactly one define() below.
 *
 *  1) Inside the project (default). Portable: move or copy the project
 *     folder and the database travels with it. data/.htaccess blocks
 *     direct downloads under Apache; on nginx/Caddy either deny /data/
 *     yourself or use one of the options below.
 *
 *         __DIR__ . '/data/auth.sqlite'
 *
 *  2) One level up, beside the project folder. Unreachable over HTTP
 *     whenever the project folder is the document root.
 *
 *         dirname(__DIR__) . '/myproject-data/auth.sqlite'
 *
 *  3) Two levels up — e.g. project in xamppfiles/htdocs/myproject,
 *     database in xamppfiles/appdata, well outside the web root.
 *
 *         dirname(__DIR__, 2) . '/appdata/auth.sqlite'
 *
 *  4) Absolute path, anywhere on the machine. Independent of where the
 *     code sits; must be writable by the web-server user.
 *
 *         '/Applications/XAMPP/xamppfiles/appdata/auth.sqlite'
 *
 *  5) Per-machine override without editing this file: set an env var
 *     (Apache: SetEnv AUTH_DB_PATH /path/to/auth.sqlite) and fall back
 *     to the default when it is absent.
 *
 *         getenv('AUTH_DB_PATH') ?: __DIR__ . '/data/auth.sqlite'
 *
 *  Several projects can share one login database: point each project's
 *  AUTH_DB_PATH at the same file using option 2, 3 or 4.
 * ------------------------------------------------------------ */

define('AUTH_DB_PATH', DATA_DIR . '/auth.sqlite');

// Same file, one folder above the project:
// define('AUTH_DB_PATH', dirname(__DIR__) . '/myproject-data/auth.sqlite');

// Same file, two folders above the project:
// define('AUTH_DB_PATH', dirname(__DIR__, 2) . '/appdata/auth.sqlite');

/* ---- MySQL / MariaDB  (AUTH_DB_DRIVER = 'mysql') -------------
 *
 *  Ignored entirely while the driver is 'sqlite', so it is safe to leave
 *  these as they are.
 *
 *  Create the database and its user once, by hand, before the first run —
 *  the app creates its tables but never the database itself:
 *
 *      CREATE DATABASE myapp CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
 *      CREATE USER 'myapp'@'localhost' IDENTIFIED BY 'a long random password';
 *      GRANT ALL ON myapp.* TO 'myapp'@'localhost';
 *
 *  ALL on that one database is what the first run needs (CREATE TABLE,
 *  CREATE INDEX, ALTER for later upgrades). Narrowing it afterwards to
 *  SELECT, INSERT, UPDATE, DELETE also works — until a template update
 *  adds a column, which is when db_migrate() needs ALTER back.
 *
 *  Several projects can share one login database: give them the same
 *  AUTH_DB_NAME. Projects that must stay separate need a database each.
 *
 *  Keep real credentials out of version control — either ignore this file
 *  or read them from the environment:
 *
 *      const AUTH_DB_PASS = ''; ->  define('AUTH_DB_PASS', getenv('MYAPP_DB_PASS') ?: '');
 * ------------------------------------------------------------ */

const AUTH_DB_HOST    = '127.0.0.1';    // '127.0.0.1' forces TCP; 'localhost' may mean the socket
const AUTH_DB_PORT    = 3306;
const AUTH_DB_NAME    = 'myapp';
const AUTH_DB_USER    = 'myapp';
const AUTH_DB_PASS    = '';
const AUTH_DB_CHARSET = 'utf8mb4';      // leave this — the schema is utf8mb4 throughout

// Connect over a Unix socket instead of host/port. Leave '' for TCP.
// XAMPP on macOS:  '/Applications/XAMPP/xamppfiles/var/mysql/mysql.sock'
const AUTH_DB_SOCKET  = '';

/* ---- First run ----------------------------------------------
 *
 *  With SETUP_KEY = '' a fresh database gets a default admin / admin account,
 *  which is fine on your own machine or a LAN. On a public server anyone who
 *  finds the site before you could sign in with it, so set a long random key
 *  instead: then no account is seeded, setup.php asks for this key, and only
 *  someone who knows it can create the first admin. The key is only used
 *  while there are no users at all.
 *
 *  Keep the real key out of version control (read it from the environment
 *  or from a git-ignored file), e.g.
 *
 *      define('SETUP_KEY', getenv('MYAPP_SETUP_KEY') ?: '');
 * ------------------------------------------------------------ */

// SETUP_KEY is defined in config.local.php (required, see the top of this file).

/* ---- Sessions --------------------------------------------- */

const SESSION_NAME           = 'icesense_sess';
const SESSION_LIFETIME       = 8 * 3600;        // users: 8 hours
const KIOSK_SESSION_LIFETIME = 30 * 24 * 3600;  // kiosks: 30 days

// "Stay signed in" checkbox on the login form. When ticked, the session
// lasts REMEMBER_ME_LIFETIME instead of SESSION_LIFETIME.
const REMEMBER_ME_ENABLED  = true;
const REMEMBER_ME_LIFETIME = 30 * 24 * 3600;    // 30 days

/* ---- Brute-force protection -------------------------------
 *
 *  Failed logins are counted per IP and blocked hard — that is the
 *  actual defence.
 *
 *  Failures are NOT counted into a per-username lockout on purpose:
 *  a lockout keyed on the username lets anyone who knows a username
 *  lock that person out of their own account (OWASP advises against
 *  it for exactly this reason). Instead, repeated failures against one
 *  username add a small delay, which slows distributed guessing without
 *  ever locking the real owner out.
 *
 *  Counting restarts after a successful login from the same IP, so an
 *  earlier typo can never lock someone out later in the day.
 * ------------------------------------------------------------ */

const RATE_LIMIT_MAX_FAILS   = 5;               // per IP, hard block
const RATE_LIMIT_WINDOW      = 15 * 60;         // seconds
const RATE_LIMIT_USER_DELAY  = true;            // slow down repeat failures per username
const RATE_LIMIT_DELAY_MAX   = 2.0;             // seconds, upper bound on that delay

/* ---- Email --------------------------------------------------
 *
 *  The template sends exactly two kinds of message: the two-factor codes
 *  set up below, and the welcome mail a new account gets. Nothing else.
 *
 *  MAIL_TRANSPORT decides how a message leaves the machine:
 *
 *    'log'   writes each message into MAIL_LOG_DIR as a .eml file and
 *            sends nothing. The default, so a fresh copy can never mail
 *            anyone by accident — and the quickest way to see what these
 *            emails look like (open the file in Mail, Thunderbird, or any
 *            text editor). Two-factor login works fully in this mode: the
 *            code is in the file.
 *    'smtp'  talks to an SMTP server directly, no library needed.
 *    'php'   hands the message to PHP's mail(), i.e. the local sendmail.
 *            Fine on a server that already relays mail; from a home or
 *            XAMPP machine it usually lands in spam, if it arrives.
 *    'none'  no outgoing mail at all. Two-factor login and the welcome
 *            mail switch themselves off with it.
 * ------------------------------------------------------------ */

const MAIL_TRANSPORT = 'none';   // no mail server set up: 2FA and welcome mail are off (see AUTH_README.md)

const MAIL_FROM      = 'no-reply@example.com';
const MAIL_FROM_NAME = APP_NAME;
const MAIL_REPLY_TO  = '';                        // '' = no Reply-To header
const MAIL_LOG_DIR   = DATA_DIR . '/mail';        // transport 'log' only

// SMTP server — used when MAIL_TRANSPORT is 'smtp'.
const SMTP_HOST       = 'smtp.example.com';
const SMTP_PORT       = 587;
const SMTP_SECURITY   = 'tls';    // 'tls' = STARTTLS (587) | 'ssl' = implicit TLS (465) | 'none'
const SMTP_USER       = '';       // '' = connect without authenticating
const SMTP_PASS       = '';
const SMTP_TIMEOUT    = 10;       // seconds; a login waits this long at worst
const SMTP_VERIFY_TLS = true;     // false only for a self-signed certificate on a LAN server

// Absolute URL of this app, used for the links inside those emails.
// Leave '' to work it out from the current request. Set it if you send mail
// from the CLI or a cron job, where there is no request to look at.
const APP_URL = '';

/* ---- Two-factor login (email codes) ------------------------
 *
 *  With this on, a correct password is only step one: the account gets a
 *  numeric code by email and has to type it in before any session exists.
 *  Codes are stored hashed, expire, and die after TWOFA_MAX_ATTEMPTS wrong
 *  guesses. Kiosk tokens are never asked for a code — nobody reads mail on
 *  an info screen.
 *
 *    'off'       no second step; the switch on account.php disappears.
 *    'optional'  every user turns it on for themselves on account.php.
 *    'required'  everyone with an email address on file gets it, and the
 *                switch disappears. Accounts *without* an address can still
 *                sign in — otherwise the seeded admin would be locked out of
 *                a fresh install — and are nagged to add one. The moment an
 *                address is saved, the next login asks for a code.
 *
 *  Locked out of an account (address typo, mail server down)? Turn it off
 *  for that one user from the terminal:
 *
 *      php manage.php twofa <username> off
 * ------------------------------------------------------------ */

const TWOFA_MODE = 'off';

const TWOFA_CODE_LENGTH       = 6;
const TWOFA_CODE_TTL          = 10 * 60;   // seconds a code stays valid
const TWOFA_MAX_ATTEMPTS      = 5;         // wrong guesses before the code dies
const TWOFA_RESEND_COOLDOWN   = 60;        // seconds between "send it again"
const TWOFA_TRUST_DEVICE_DAYS = 30;        // "don't ask again on this device"; 0 = always ask

/* ---- Welcome email -----------------------------------------
 *
 *  Sent when an account is created with an email address on it: what the
 *  app is, the username, and a link to the login page.
 * ------------------------------------------------------------ */

const WELCOME_EMAIL = true;

// Put the password the admin typed into that welcome mail. Off by default:
// email is rarely encrypted the whole way and it sits in the mailbox for
// years. With it off, the admin passes the first password on some other way
// (in person, chat, phone) and the mail just says so.
const WELCOME_EMAIL_INCLUDE_PASSWORD = false;

/* ---- Transport security ----------------------------------- */

// Redirect http:// to https:// and send HSTS. Leave false for local
// XAMPP/dev work; turn on once the project is served over HTTPS.
// FORCE_HTTPS is defined at the top (default true; config.local.php may set false for tests).

// Send X-Frame-Options / CSP / nosniff / Referrer-Policy on HTML pages.
// Turn off only if the app must be embedded in a frame or load assets
// from another domain.
const SECURITY_HEADERS = true;

// Set to true ONLY when the app sits behind a reverse proxy you control
// (nginx, Traefik, Cloudflare). It makes the app trust X-Forwarded-For
// and X-Forwarded-Proto, which a client can forge if nothing strips them.
const TRUST_PROXY = false;

/* ---- Log ---------------------------------------------------- */

const LOG_RETENTION_DAYS = 90;                  // 0 = keep forever
const LOG_PAGE_SIZE      = 50;                  // rows per page in the admin log
