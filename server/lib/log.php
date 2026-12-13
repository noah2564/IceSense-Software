<?php
/** Auth-log querying: filtering, search and pagination.
 *  Shared by admin.php (table) and api/log_export.php (CSV). */

/**
 * Builds the WHERE clause for a filter + search combination.
 * @return array{0: string, 1: array}  [sql, bound params]
 */
function log_where(string $filter, string $search): array
{
    $sql = [];
    $params = [];

    switch ($filter) {
        case 'user':   $sql[] = "auth_type = 'user'";   break;
        case 'kiosk':  $sql[] = "auth_type = 'kiosk'";  break;
        case 'api':    $sql[] = "auth_type = 'api'";    break;
        case 'fail':   $sql[] = "(event LIKE '%_fail' OR event = 'session_revoked')"; break;
        case 'admin':  $sql[] = "auth_type = 'system'"; break;
        // Everything email: messages sent, codes asked for, addresses changed.
        case 'mail':   $sql[] = "(event LIKE 'email_%' OR event LIKE 'twofa_%')"; break;
    }

    if ($search !== '') {
        $sql[] = '(subject LIKE ? OR ip LIKE ? OR event LIKE ? OR details LIKE ?)';
        $like = '%' . $search . '%';
        array_push($params, $like, $like, $like, $like);
    }

    return [$sql ? 'WHERE ' . implode(' AND ', $sql) : '', $params];
}

function log_count(string $filter, string $search): int
{
    [$where, $params] = log_where($filter, $search);
    $st = db()->prepare("SELECT COUNT(*) FROM auth_log $where");
    $st->execute($params);
    return (int)$st->fetchColumn();
}

function log_rows(string $filter, string $search, int $limit, int $offset = 0): array
{
    [$where, $params] = log_where($filter, $search);
    $st = db()->prepare("SELECT * FROM auth_log $where ORDER BY id DESC LIMIT ? OFFSET ?");
    foreach ($params as $i => $p) $st->bindValue($i + 1, $p);
    $st->bindValue(count($params) + 1, $limit, PDO::PARAM_INT);
    $st->bindValue(count($params) + 2, $offset, PDO::PARAM_INT);
    $st->execute();
    return $st->fetchAll();
}
