<?php
/**
 * Per-server settings for the IceSense data server.
 *
 * Copy this file to config.local.php (same folder) on the host and edit it.
 * config.local.php is git-ignored: the setup key never ends up in the repo.
 */

// Required. Only someone who knows this key can create the first admin account
// on setup.php (nothing is seeded, so there is no admin/admin on a public site).
// Make one with:  php -r 'echo bin2hex(random_bytes(16)), "\n";'
// or any password generator (12+ characters).
define('SETUP_KEY', 'paste-a-long-random-string-here');

// Where the two SQLite files live (auth.sqlite + icesense.sqlite).
// Default: the data/ folder next to this file, protected by data/.htaccess.
// Better on shared hosting: a folder OUTSIDE the public web folder, e.g. when the
// app is in /home/you/public_html/icesense, one at /home/you/icesense-data:
// define('DATA_DIR', dirname(__DIR__, 2) . '/icesense-data');

// Plain-http testing only (php -S on your laptop). Leave it out on the real host.
// define('FORCE_HTTPS', false);
