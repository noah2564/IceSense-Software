<?php
require_once __DIR__ . '/lib/auth.php';
logout();
// ?loggedout=1 tells login.js to suppress silent auto sign-in, so logging
// out doesn't immediately log the user back in via a saved credential.
redirect('index.php?loggedout=1');
