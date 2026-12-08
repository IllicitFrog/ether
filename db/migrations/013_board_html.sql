-- Board posts switch from markdown to rich text: bodies are HTML authored by
-- the WYSIWYG editor (sanitized with DOMPurify at render time). Existing
-- markdown bodies are converted best-effort — the constructs the composer
-- emitted (headings, bold/italic, code, lists, quotes, links, images).

ALTER TABLE board_posts RENAME COLUMN body_md TO body;

UPDATE board_posts SET body = regexp_replace(body, '```(\s*\n?)([^`]*)\n```',
                                             '<pre><code>\2</code></pre>', 'g');
UPDATE board_posts SET body = regexp_replace(body, '^### (.*)$', '<h3>\1</h3>', 'gn');
UPDATE board_posts SET body = regexp_replace(body, '^## (.*)$', '<h2>\1</h2>', 'gn');
UPDATE board_posts SET body = regexp_replace(body, '^# (.*)$', '<h1>\1</h1>', 'gn');
UPDATE board_posts SET body = regexp_replace(body, '!\[([^\]]*)\]\(([^)]+)\)',
                                             '<img src="\2" alt="\1">', 'g');
UPDATE board_posts SET body = regexp_replace(body, '\[([^\]]+)\]\(([^)]+)\)',
                                             '<a href="\2">\1</a>', 'g');
UPDATE board_posts SET body = regexp_replace(body, '\*\*([^*]+)\*\*', '<b>\1</b>', 'g');
UPDATE board_posts SET body = regexp_replace(body, '__([^_]+)__', '<b>\1</b>', 'g');
UPDATE board_posts SET body = regexp_replace(body, '(?<![*\w])\*([^*]+)\*(?![*\w])', '<i>\1</i>', 'g');
UPDATE board_posts SET body = regexp_replace(body, '(?<![_\w])_([^_]+)_(?![_\w])', '<i>\1</i>', 'g');
UPDATE board_posts SET body = regexp_replace(body, '`([^`]+)`', '<code>\1</code>', 'g');
UPDATE board_posts SET body = regexp_replace(body, '^> ?(.*)$', '<blockquote>\1</blockquote>', 'gn');
UPDATE board_posts SET body = regexp_replace(body, '^[-*] (.*)$', '<li>\1</li>', 'gn');
UPDATE board_posts SET body = replace(body, chr(10) || chr(10), '<br><br>');
UPDATE board_posts SET body = replace(body, chr(10), '<br>');
