<?php
/**
 * Custom groups.
 *
 * Roles are ranked and a user has exactly one. Groups are flat, created per
 * project at runtime, and a user can be in any number of them.
 *
 * Every group carries its own display details — label, colour, description —
 * so showing a group anywhere in your app is a one-liner:
 *
 *   $g = group_get('warehouse');            // ['name','label','description','color','member_count',…]
 *   echo group_badge($g);                   // <span class="badge group g-blue">Warehouse</span>
 *   foreach (group_members($g) as $m) …     // the people in it
 *
 *   foreach (user_groups($userId) as $g)    // full rows, not just names
 *   foreach (group_list(true) as $g)        // every group, members included
 */

require_once __DIR__ . '/db.php';
require_once __DIR__ . '/roles.php';
require_once __DIR__ . '/helpers.php';

/** Colours a group badge can use. Keys map to .badge.g-* in style.css. */
function group_colors(): array
{
    return ['slate' => 'Slate', 'blue' => 'Blue', 'green' => 'Green', 'amber' => 'Amber',
            'red' => 'Red', 'violet' => 'Violet', 'teal' => 'Teal', 'pink' => 'Pink'];
}

function group_color_ok(?string $c): string
{
    return isset(group_colors()[$c]) ? (string)$c : 'slate';
}

/* ---------------- reading ---------------- */

const GROUP_SELECT = 'SELECT g.*, (SELECT COUNT(*) FROM group_members m WHERE m.group_id = g.id) AS member_count
                      FROM user_groups g';

/**
 * Every group, alphabetical, each with its member_count.
 * @param bool $withMembers also attach the member rows under ['members']
 */
function group_list(bool $withMembers = false): array
{
    if (!AUTH_ENABLE_GROUPS) return [];

    $groups = db()->query(GROUP_SELECT . ' ORDER BY g.name')->fetchAll();
    if (!$withMembers || !$groups) return $groups;

    $byId = [];
    foreach ($groups as $i => $g) { $groups[$i]['members'] = []; $byId[(int)$g['id']] = $i; }

    $rows = db()->query(
        'SELECT m.group_id, u.id, u.username, u.display_name, u.role, u.is_active, u.last_login_at
         FROM group_members m JOIN users u ON u.id = m.user_id
         ORDER BY u.username'
    )->fetchAll();
    foreach ($rows as $r) {
        $gid = (int)$r['group_id'];
        unset($r['group_id']);
        if (isset($byId[$gid])) $groups[$byId[$gid]]['members'][] = $r;
    }
    return $groups;
}

/** One group by id, by name, or straight through if you already hold the row. */
function group_get(int|string|array|null $ref): ?array
{
    if (!AUTH_ENABLE_GROUPS || $ref === null || $ref === '') return null;
    if (is_array($ref)) return $ref;

    $byId = is_int($ref) || ctype_digit((string)$ref);
    $st = db()->prepare(GROUP_SELECT . ($byId ? ' WHERE g.id = ?' : ' WHERE g.name = ?'));
    $st->execute([$byId ? (int)$ref : trim((string)$ref)]);
    return $st->fetch() ?: null;
}

/** The users in a group (id, username, display_name, role, is_active, joined_at). */
function group_members(int|string|array|null $ref, bool $activeOnly = false): array
{
    $g = group_get($ref);
    if (!$g) return [];

    $st = db()->prepare(
        'SELECT u.id, u.username, u.display_name, u.role, u.is_active, u.last_login_at, m.added_at AS joined_at
         FROM group_members m JOIN users u ON u.id = m.user_id
         WHERE m.group_id = ?' . ($activeOnly ? ' AND u.is_active = 1' : '') . '
         ORDER BY u.username'
    );
    $st->execute([(int)$g['id']]);
    return $st->fetchAll();
}

/** Full group rows for one user — everything you need to render them. */
function user_groups(int $userId): array
{
    if (!AUTH_ENABLE_GROUPS) return [];
    $st = db()->prepare(
        'SELECT g.*, m.added_at AS joined_at
         FROM group_members m JOIN user_groups g ON g.id = m.group_id
         WHERE m.user_id = ? ORDER BY g.name'
    );
    $st->execute([$userId]);
    return $st->fetchAll();
}

/** Just the names — what the session carries for fast in_group() checks. */
function user_group_names(int $userId): array
{
    if (!AUTH_ENABLE_GROUPS) return [];
    $st = db()->prepare('SELECT g.name FROM group_members m JOIN user_groups g ON g.id = m.group_id
                         WHERE m.user_id = ? ORDER BY g.name');
    $st->execute([$userId]);
    return $st->fetchAll(PDO::FETCH_COLUMN);
}

function user_group_ids(int $userId): array
{
    if (!AUTH_ENABLE_GROUPS) return [];
    $st = db()->prepare('SELECT group_id FROM group_members WHERE user_id = ?');
    $st->execute([$userId]);
    return array_map('intval', $st->fetchAll(PDO::FETCH_COLUMN));
}

/** Groups of every user in one query: [user_id => [group row, …]]. */
function groups_by_user(): array
{
    if (!AUTH_ENABLE_GROUPS) return [];
    $rows = db()->query('SELECT m.user_id, g.* FROM group_members m JOIN user_groups g ON g.id = m.group_id
                         ORDER BY g.name')->fetchAll();
    $out = [];
    foreach ($rows as $r) {
        $uid = (int)$r['user_id'];
        unset($r['user_id']);
        $out[$uid][] = $r;
    }
    return $out;
}

/* ---------------- display ---------------- */

/** Human name of a group row (falls back to the machine name). */
function group_title(array $g): string
{
    return ($g['label'] ?? '') !== '' ? $g['label'] : ($g['name'] ?? '');
}

/** Ready-made badge, escaped. Pass a row, a name or an id. */
function group_badge(int|string|array|null $ref): string
{
    $g = group_get($ref);
    if (!$g) return '';
    $title = $g['description'] !== '' ? ' title="' . e($g['description']) . '"' : '';
    return '<span class="badge group g-' . e(group_color_ok($g['color'])) . '"' . $title . '>'
         . e(group_title($g)) . '</span>';
}

/** Badges for a list of group rows, or a muted dash when there are none. */
function group_badges(array $groups, string $empty = '—'): string
{
    if (!$groups) return '<span class="muted">' . e($empty) . '</span>';
    return implode(' ', array_map('group_badge', $groups));
}

/* ---------------- writing ---------------- */

function validate_group_name(string $name): ?string
{
    if (!preg_match('/^[a-z0-9][a-z0-9._-]{1,31}$/i', $name)) {
        return 'Group name must be 2–32 characters: letters, digits, dot, dash, underscore.';
    }
    return null;
}

function group_name_taken(string $name, int $exceptId = 0): bool
{
    $st = db()->prepare('SELECT 1 FROM user_groups WHERE name = ? AND id != ?');
    $st->execute([trim($name), $exceptId]);
    return (bool)$st->fetchColumn();
}

function create_group(string $name, string $label = '', string $description = '', string $color = 'slate'): int
{
    db()->prepare('INSERT INTO user_groups (name, label, description, color) VALUES (?,?,?,?)')
        ->execute([trim($name), sql_fit(trim($label), 190), sql_fit(trim($description), 255),
                   group_color_ok($color)]);
    return (int)db()->lastInsertId();
}

function update_group(int $id, string $name, string $label, string $description, string $color): void
{
    db()->prepare('UPDATE user_groups SET name = ?, label = ?, description = ?, color = ? WHERE id = ?')
        ->execute([trim($name), sql_fit(trim($label), 190), sql_fit(trim($description), 255),
                   group_color_ok($color), $id]);
}

/** Memberships go with it — group_members has ON DELETE CASCADE. */
function delete_group(int $id): void
{
    db()->prepare('DELETE FROM user_groups WHERE id = ?')->execute([$id]);
}

function add_user_to_group(int $userId, int $groupId): void
{
    db()->prepare(sql_insert_ignore() . ' group_members (user_id, group_id) VALUES (?,?)')
        ->execute([$userId, $groupId]);
}

function remove_user_from_group(int $userId, int $groupId): void
{
    db()->prepare('DELETE FROM group_members WHERE user_id = ? AND group_id = ?')
        ->execute([$userId, $groupId]);
}

/**
 * Replaces a user's whole membership list with $groupIds.
 * @return array{added: string[], removed: string[]}  group names, for the log
 */
function set_user_groups(int $userId, array $groupIds): array
{
    $wanted = array_values(array_unique(array_map('intval', $groupIds)));
    $known  = array_column(group_list(), 'name', 'id');
    $wanted = array_values(array_filter($wanted, fn(int $id) => isset($known[$id])));
    $have   = user_group_ids($userId);

    $add    = array_diff($wanted, $have);
    $remove = array_diff($have, $wanted);

    $pdo = db();
    $pdo->beginTransaction();
    foreach ($add as $id)    add_user_to_group($userId, $id);
    foreach ($remove as $id) remove_user_from_group($userId, $id);
    $pdo->commit();

    return [
        'added'   => array_values(array_map(fn(int $id) => $known[$id], $add)),
        'removed' => array_values(array_map(fn(int $id) => $known[$id], $remove)),
    ];
}
