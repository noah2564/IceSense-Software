<?php
/** Import a relay file saved on a board's page ("Save file") when the phone could not upload it. */

require_once __DIR__ . '/lib/auth.php';
require_once __DIR__ . '/lib/readings.php';
require_once __DIR__ . '/lib/layout.php';

$auth = require_login(['user']);
page_start('Import', 'import', $auth, ['assets/import.js']);
?>
<main class="container">
    <section class="panel">
        <div class="panel-head"><h2>Import a relay file</h2></div>
        <p>For a board without internet: on its page (<b>Settings → Phone relay</b>) choose <b>Save file</b>, then
            pick that file here. The board signed every batch with its token, so the file can't be altered and the
            data goes to the right device. Readings that are already stored are skipped.</p>

        <label class="drop" id="drop">
            <input type="file" id="file" accept=".txt,text/plain" class="sr-only">
            <span><b>Choose a file</b> or drop it here</span><br>
            <span class="muted small">icesense-…-relay-….txt</span>
        </label>

        <div id="progress-box" hidden>
            <p><span id="p-text"></span></p>
            <progress id="progress" max="1" value="0"></progress>
        </div>
        <p class="msg" id="msg" hidden></p>
        <pre class="result" id="details" hidden></pre>
    </section>
</main>
<?php page_end();
