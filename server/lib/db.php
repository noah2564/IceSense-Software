<?php
/**
 * Database connection + one-time schema bootstrap. Use db() everywhere.
 *
 * The template speaks two dialects:
 *
 *   'sqlite'  one file, no server, nothing to install — the default.
 *   'mysql'   a real MySQL or MariaDB server, for projects that already have
 *             one, need several web servers on one database, or want the
 *             backup and replication tooling that comes with it.
 *
 * AUTH_DB_DRIVER in config.php picks one and nothing else in the app has to
 * care: the schema below is written once in a neutral dialect that db_ddl()
 * translates, and the handful of runtime differences are behind sql_now() and
 * sql_insert_ignore(). Every timestamp is UTC on both drivers.
 */

require_once __DIR__ . '/../config.php';
require_once __DIR__ . '/roles.php';

/** 'sqlite' | 'mysql' — anything else falls back to SQLite. */
function db_driver(): string
{
    $d = strtolower(trim(defined('AUTH_DB_DRIVER') ? (string)AUTH_DB_DRIVER : 'sqlite'));
    return in_array($d, ['mysql', 'mariadb'], true) ? 'mysql' : 'sqlite';
}

function db_is_mysql(): bool
{
    return db_driver() === 'mysql';
}

function db(): PDO
{
    static $pdo = null;
    if ($pdo !== null) return $pdo;

    $pdo = db_is_mysql() ? db_connect_mysql() : db_connect_sqlite();

    if (!db_table_exists($pdo, 'users')) db_create_schema($pdo);
    else                                 db_migrate($pdo);

    return $pdo;
}

/* ---------------- connecting ---------------- */

/** The file — and any missing folder along its path — is created on first run. */
function db_connect_sqlite(): PDO
{
    $dir = dirname(AUTH_DB_PATH);
    if (!is_dir($dir)) mkdir($dir, 0775, true);

    $pdo = new PDO('sqlite:' . AUTH_DB_PATH, null, null, [
        PDO::ATTR_ERRMODE            => PDO::ERRMODE_EXCEPTION,
        PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
    ]);
    $pdo->exec('PRAGMA journal_mode = WAL');
    $pdo->exec('PRAGMA busy_timeout = 5000');
    $pdo->exec('PRAGMA foreign_keys = ON');   // off by default in SQLite

    return $pdo;
}

/**
 * The database itself has to exist already (see the README) — the tables in it
 * do not, those are created here on first run like they are for SQLite.
 */
function db_connect_mysql(): PDO
{
    $dsn = AUTH_DB_SOCKET !== ''
        ? 'mysql:unix_socket=' . AUTH_DB_SOCKET
        : 'mysql:host=' . AUTH_DB_HOST . ';port=' . AUTH_DB_PORT;
    $dsn .= ';dbname=' . AUTH_DB_NAME . ';charset=' . AUTH_DB_CHARSET;

    try {
        $pdo = new PDO($dsn, AUTH_DB_USER, AUTH_DB_PASS, [
            PDO::ATTR_ERRMODE            => PDO::ERRMODE_EXCEPTION,
            PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
            // Real prepared statements. With PDO's emulation on, every bound
            // value is sent as a string and MySQL rejects LIMIT '50'.
            PDO::ATTR_EMULATE_PREPARES   => false,
        ]);
    } catch (PDOException $e) {
        // The usual causes are a database that was never created, wrong
        // credentials, or a server that is not running — say so plainly
        // instead of dumping a driver error on the login page.
        throw new RuntimeException(
            'Cannot reach the MySQL database "' . AUTH_DB_NAME . '" as user "' . AUTH_DB_USER . '": '
            . $e->getMessage() . ' — check AUTH_DB_* in config.php, and that the database exists '
            . '(CREATE DATABASE `' . AUTH_DB_NAME . '` CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;).',
            0, $e
        );
    }

    // Everything this template stores is UTC. This makes CURRENT_TIMESTAMP —
    // the DEFAULT on created_at — UTC as well, whatever zone the server runs in.
    $pdo->exec("SET time_zone = '+00:00'");

    return $pdo;
}

/* ---------------- portable DDL ---------------- */

/**
 * Translates the neutral dialect the schema below is written in.
 *
 *   {PK}     auto-incrementing primary key
 *   {FK}     integer pointing at a {PK} (MySQL insists the types match)
 *   {INT}    whole number          {BOOL}  0/1 flag
 *   {S:n}    text of at most n characters  (MySQL wants a length, SQLite does not)
 *   {DT}     UTC date-and-time, 'YYYY-MM-DD HH:MM:SS'
 *   {NOW}    DEFAULT expression standing for "the moment the row was written"
 *   {CI}     compare this column case-insensitively
 *   {OPTS}   per-table storage options
 */
function db_ddl(string $sql): string
{
    $map = db_is_mysql() ? [
        '{PK}'   => 'INT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY',
        '{FK}'   => 'INT UNSIGNED',
        '{INT}'  => 'INT',
        '{BOOL}' => 'TINYINT',
        '{DT}'   => 'DATETIME',
        '{NOW}'  => 'CURRENT_TIMESTAMP',      // UTC, because of the SET time_zone above
        '{CI}'   => '',                       // utf8mb4_unicode_ci already ignores case
        '{OPTS}' => ' ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci',
    ] : [
        '{PK}'   => 'INTEGER PRIMARY KEY AUTOINCREMENT',
        '{FK}'   => 'INTEGER',
        '{INT}'  => 'INTEGER',
        '{BOOL}' => 'INTEGER',
        '{DT}'   => 'TEXT',
        '{NOW}'  => "(datetime('now'))",
        '{CI}'   => 'COLLATE NOCASE',
        '{OPTS}' => '',
    ];

    $sql = strtr($sql, $map);
    return preg_replace_callback(
        '/\{S:(\d+)\}/',
        fn(array $m) => db_is_mysql() ? "VARCHAR($m[1])" : 'TEXT',
        $sql
    );
}

/** Translates a script and runs it one statement at a time (PDO::exec on
 *  MySQL takes a single statement, SQLite is happy either way). */
function db_run(PDO $pdo, string $sql): void
{
    foreach (explode(";\n", db_ddl($sql) . "\n") as $stmt) {
        $stmt = trim($stmt, " \t\n\r;");
        if ($stmt !== '') $pdo->exec($stmt);
    }
}

/* ---------------- looking at what is already there ---------------- */

function db_table_exists(PDO $pdo, string $table): bool
{
    $st = $pdo->prepare(db_is_mysql()
        ? 'SELECT 1 FROM information_schema.tables WHERE table_schema = DATABASE() AND table_name = ?'
        : "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?");
    $st->execute([$table]);
    return (bool)$st->fetchColumn();
}

/** @return string[] column names of $table */
function db_columns(PDO $pdo, string $table): array
{
    if (db_is_mysql()) {
        // Fetched by position: MySQL 8 spells these keys COLUMN_NAME, 5.7 column_name.
        $st = $pdo->prepare('SELECT column_name FROM information_schema.columns
                             WHERE table_schema = DATABASE() AND table_name = ?');
        $st->execute([$table]);
        return $st->fetchAll(PDO::FETCH_COLUMN);
    }
    return array_column($pdo->query("PRAGMA table_info($table)")->fetchAll(), 'name');
}

/** Adds a column if this database has not got it yet. $type is neutral dialect. */
function db_add_column(PDO $pdo, string $table, string $column, string $type): void
{
    if (in_array($column, db_columns($pdo, $table), true)) return;
    $pdo->exec("ALTER TABLE $table ADD COLUMN $column " . db_ddl($type));
}

/* ---------------- the schema ---------------- */

/** Adds columns and tables introduced after a project already went live. */
function db_migrate(PDO $pdo): void
{
    // Bumped to sign a user out of every device at once (see logout_everywhere()).
    db_add_column($pdo, 'users', 'session_epoch', '{INT} NOT NULL DEFAULT 0');

    // Drives the "still using the default password" warning without a bcrypt
    // check on every page load.
    db_add_column($pdo, 'users', 'must_change_password', '{BOOL} NOT NULL DEFAULT 0');

    // Custom groups arrived after the first version of this template.
    if (!db_table_exists($pdo, 'user_groups')) db_run($pdo, db_groups_sql());

    // Email addresses, and the two-factor switch that needs one.
    db_add_column($pdo, 'users', 'email',             "{S:255} NOT NULL DEFAULT ''");
    db_add_column($pdo, 'users', 'email_verified_at', '{DT}');
    db_add_column($pdo, 'users', 'twofa_enabled',     '{BOOL} NOT NULL DEFAULT 0');
    if (!db_table_exists($pdo, 'email_codes')) db_run($pdo, db_twofa_sql());

    // Bumped when a kiosk token is rotated, to sign out devices still holding
    // a session that was opened with the old secret (see rotate_kiosk_token()).
    db_add_column($pdo, 'kiosk_tokens', 'session_epoch', '{INT} NOT NULL DEFAULT 0');
    db_add_column($pdo, 'kiosk_tokens', 'rotated_at',    '{DT}');

    // API tokens share the table: 'kiosk' opens a UI session, 'api' only
    // authenticates requests to endpoints (see require_api_token()).
    db_add_column($pdo, 'kiosk_tokens', 'kind',         "{S:10} NOT NULL DEFAULT 'kiosk'");
    db_add_column($pdo, 'kiosk_tokens', 'last_used_ip', "{S:64} NOT NULL DEFAULT ''");
}

/** One-time email codes, and the browsers that may skip them. */
function db_twofa_sql(): string
{
    return <<<'SQL'
CREATE TABLE email_codes (
    id          {PK},
    user_id     {FK} NOT NULL,
    purpose     {S:32} NOT NULL,                     -- 'twofa' | 'email_verify'
    code_hash   {S:255} NOT NULL,                    -- the code itself is only ever in the email
    email       {S:255} NOT NULL DEFAULT '',         -- address it went to (for email_verify: the new one)
    attempts    {INT} NOT NULL DEFAULT 0,            -- wrong guesses; TWOFA_MAX_ATTEMPTS kills the code
    created_at  {DT} NOT NULL DEFAULT {NOW},
    expires_at  {DT} NOT NULL,
    consumed_at {DT},                                -- set the moment it is used, so it works once
    FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE
){OPTS};
CREATE INDEX idx_email_codes_user ON email_codes (user_id, purpose);

CREATE TABLE trusted_devices (
    id           {PK},
    user_id      {FK} NOT NULL,
    token_hash   {S:64} NOT NULL UNIQUE,             -- sha256 of the cookie value
    label        {S:190} NOT NULL DEFAULT '',        -- "Chrome on macOS", for the account page
    created_at   {DT} NOT NULL DEFAULT {NOW},
    last_used_at {DT},
    expires_at   {DT} NOT NULL,
    FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE
){OPTS};
CREATE INDEX idx_trusted_devices_user ON trusted_devices (user_id);
SQL;
}

/** Group definitions + the user↔group membership table. */
function db_groups_sql(): string
{
    return <<<'SQL'
CREATE TABLE user_groups (
    id          {PK},
    name        {S:64} NOT NULL UNIQUE {CI},         -- machine name used in code: in_group('warehouse')
    label       {S:190} NOT NULL DEFAULT '',         -- shown in the UI; falls back to name
    description {S:255} NOT NULL DEFAULT '',
    color       {S:16} NOT NULL DEFAULT 'slate',     -- badge colour, see group_colors()
    created_at  {DT} NOT NULL DEFAULT {NOW}
){OPTS};

CREATE TABLE group_members (
    user_id  {FK} NOT NULL,
    group_id {FK} NOT NULL,
    added_at {DT} NOT NULL DEFAULT {NOW},
    PRIMARY KEY (user_id, group_id),
    FOREIGN KEY (user_id)  REFERENCES users(id)       ON DELETE CASCADE,
    FOREIGN KEY (group_id) REFERENCES user_groups(id) ON DELETE CASCADE
){OPTS};
CREATE INDEX idx_group_members_group ON group_members (group_id);
SQL;
}

function db_create_schema(PDO $pdo): void
{
    db_run($pdo, <<<'SQL'
CREATE TABLE users (
    id            {PK},
    username      {S:64} NOT NULL UNIQUE {CI},
    display_name  {S:190} NOT NULL DEFAULT '',
    password_hash {S:255} NOT NULL,
    role          {S:32} NOT NULL DEFAULT 'user',    -- one of the keys in AUTH_ROLES (config.php)
    is_active     {BOOL} NOT NULL DEFAULT 1,
    session_epoch {INT} NOT NULL DEFAULT 0,          -- bumped to sign out every device
    must_change_password {BOOL} NOT NULL DEFAULT 0,  -- drives the default-password warning
    email         {S:255} NOT NULL DEFAULT '',       -- where 2FA codes and the welcome mail go
    email_verified_at {DT},                          -- set once the owner typed a code from that address
    twofa_enabled {BOOL} NOT NULL DEFAULT 0,         -- per-user switch; TWOFA_MODE can override it
    created_at    {DT} NOT NULL DEFAULT {NOW},
    last_login_at {DT}
){OPTS};

CREATE TABLE kiosk_tokens (
    id            {PK},
    label         {S:190} NOT NULL,
    token_hash    {S:64} NOT NULL UNIQUE,            -- sha256 of the token; plaintext is shown only once
    is_active     {BOOL} NOT NULL DEFAULT 1,
    session_epoch {INT} NOT NULL DEFAULT 0,          -- bumped on rotation to sign out the old devices
    expires_at    {DT},                              -- NULL = never expires (UTC datetime)
    created_at    {DT} NOT NULL DEFAULT {NOW},
    rotated_at    {DT},                              -- when the secret was last replaced
    last_used_at  {DT},
    kind          {S:10} NOT NULL DEFAULT 'kiosk',   -- 'kiosk' (UI login) | 'api' (request header only)
    last_used_ip  {S:64} NOT NULL DEFAULT ''
){OPTS};

CREATE TABLE auth_log (
    id         {PK},
    created_at {DT} NOT NULL DEFAULT {NOW},          -- UTC
    event      {S:48} NOT NULL,                      -- login_ok, login_fail, logout, setup, user_*, token_*
    auth_type  {S:16} NOT NULL DEFAULT 'system',     -- 'user' | 'kiosk' | 'api' | 'system'
    subject    {S:190} NOT NULL DEFAULT '',          -- username or token label
    ip         {S:64} NOT NULL DEFAULT '',
    user_agent {S:255} NOT NULL DEFAULT '',
    details    {S:500} NOT NULL DEFAULT ''
){OPTS};
CREATE INDEX idx_auth_log_created ON auth_log (created_at);
CREATE INDEX idx_auth_log_rate    ON auth_log (event, ip, created_at);
SQL);

    db_run($pdo, db_groups_sql());
    db_run($pdo, db_twofa_sql());

    // With a SETUP_KEY (public servers) nobody is seeded: setup.php creates
    // the first admin, and only for someone who knows the key.
    if (SETUP_KEY !== '') {
        $pdo->exec("INSERT INTO auth_log (event, auth_type, subject, details)
                    VALUES ('setup', 'system', '', 'database created — waiting for the first admin (setup key)')");
        return;
    }

    // Default admin account — log in with admin / admin. It gets the highest
    // level in AUTH_ROLES. The UI shows a warning until the password changes.
    $pdo->prepare('INSERT INTO users (username, display_name, password_hash, role, must_change_password)
                   VALUES (?,?,?,?,1)')
        ->execute(['admin', 'Administrator', password_hash('admin', PASSWORD_DEFAULT), role_top()]);
    $pdo->exec("INSERT INTO auth_log (event, auth_type, subject, details)
                VALUES ('setup', 'system', 'admin', 'default admin account seeded — change its password')");
}

/* ---------------- the two runtime differences ---------------- */

/** SQL expression for "now", UTC, for use inside a query string. */
function sql_now(): string
{
    return db_is_mysql() ? 'UTC_TIMESTAMP()' : "datetime('now')";
}

/**
 * Trims free text to the width of the column it is going into. SQLite stores a
 * string of any length; MySQL refuses an over-long one outright, so the writers
 * clamp rather than let an otherwise valid save blow up. The widths are the
 * {S:n} numbers in the schema above.
 */
function sql_fit(string $value, int $max): string
{
    return mb_substr($value, 0, $max);
}

/** INSERT that quietly does nothing when the row is already there. */
function sql_insert_ignore(): string
{
    return db_is_mysql() ? 'INSERT IGNORE INTO' : 'INSERT OR IGNORE INTO';
}
