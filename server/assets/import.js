/* Import page: sends a saved relay file to api/relay.php in small groups of lines
   (keeps each request under the host's upload limit), with progress and totals. */
(() => {
    'use strict';

    const $ = (id) => document.getElementById(id);
    const MAX_LINES = 50;
    const MAX_BYTES = 1024 * 1024;
    const LINE_RE = /^[0-9a-f]{64} \{/;

    const say = (text, kind) => {
        $('msg').textContent = text;
        $('msg').className = 'msg ' + kind;
        $('msg').hidden = false;
    };

    function groups(lines) {
        const out = [];
        let cur = [], bytes = 0;
        lines.forEach((l) => {
            const n = new Blob([l]).size + 1;
            if (cur.length && (cur.length >= MAX_LINES || bytes + n > MAX_BYTES)) { out.push(cur); cur = []; bytes = 0; }
            cur.push(l);
            bytes += n;
        });
        if (cur.length) out.push(cur);
        return out;
    }

    async function importFile(file) {
        $('details').hidden = true;
        $('msg').hidden = true;
        const text = await file.text();
        const lines = text.split(/\r?\n/).map((l) => l.trim()).filter(Boolean);
        const good = lines.filter((l) => LINE_RE.test(l));
        if (!good.length) {
            say('This is not a relay file: no signed lines found. Use the file from the board\'s "Save file" button.', 'error');
            return;
        }
        const parts = groups(good);
        const total = { stored: 0, duplicates: 0, rejected: 0, lines: 0, failed: 0 };
        const notes = [];
        if (good.length < lines.length) notes.push((lines.length - good.length) + ' line(s) skipped: not signed batches.');
        $('progress-box').hidden = false;
        $('progress').max = good.length;
        $('file').disabled = true;

        let sent = 0, stop = null;
        for (let g = 0; g < parts.length && !stop; g++) {
            $('p-text').textContent = 'Sending ' + file.name + ': batch ' + (sent + 1) + '–' + (sent + parts[g].length) + ' of ' + good.length;
            let res, j;
            try {
                res = await fetch('api/relay.php', { method: 'POST', headers: { 'Content-Type': 'text/plain' }, body: parts[g].join('\n') + '\n' });
                j = await res.json();
            } catch (e) {
                stop = 'Network error: ' + e.message + '. Nothing was lost; import the file again to continue.';
                break;
            }
            if (res.status === 429 || res.status === 413 || !Array.isArray(j.lines)) {
                stop = j.error || 'HTTP ' + res.status;
                break;
            }
            j.lines.forEach((l) => {
                total.lines++;
                if (l.ok) {
                    total.stored += l.stored; total.duplicates += l.duplicates; total.rejected += l.rejected;
                    if (l.rejected) notes.push('Batch ' + (sent + l.line) + ': ' + l.rejected + ' row(s) rejected ('
                        + Object.entries(l.rejected_reasons || {}).map(([k, v]) => k + ' ' + v).join(', ') + ').');
                } else {
                    total.failed++;
                    notes.push('Batch ' + (sent + l.line) + ': ' + l.error);
                }
            });
            // A wrong signature counts as a failed login for this address: don't send more of the same file.
            if (j.lines.some((l) => !l.ok && l.status === 401)) {
                stop = 'The signature does not match any token. Was the board\'s token changed after the file was saved? '
                    + 'Save a new file on the board and import that one.';
            }
            sent += parts[g].length;
            $('progress').value = sent;
        }

        $('file').disabled = false;
        $('file').value = '';
        $('p-text').textContent = file.name + ': ' + sent + ' of ' + good.length + ' batches sent.';
        const summary = total.stored.toLocaleString() + ' readings stored, ' + total.duplicates.toLocaleString()
            + ' already there' + (total.rejected ? ', ' + total.rejected + ' rejected' : '')
            + (total.failed ? '; ' + total.failed + ' batch(es) refused' : '') + '.';
        if (stop) say(stop + ' So far: ' + summary, 'error');
        else say(summary, total.failed || total.rejected ? 'warn' : 'ok');
        if (notes.length) {
            $('details').textContent = notes.slice(0, 200).join('\n') + (notes.length > 200 ? '\n…' : '');
            $('details').hidden = false;
        }
    }

    $('file').addEventListener('change', () => { if ($('file').files[0]) importFile($('file').files[0]); });
    const drop = $('drop');
    ['dragenter', 'dragover'].forEach((t) => drop.addEventListener(t, (e) => { e.preventDefault(); drop.classList.add('over'); }));
    ['dragleave', 'drop'].forEach((t) => drop.addEventListener(t, () => drop.classList.remove('over')));
    drop.addEventListener('drop', (e) => {
        e.preventDefault();
        if (e.dataTransfer.files[0] && !$('file').disabled) importFile(e.dataTransfer.files[0]);
    });
})();
