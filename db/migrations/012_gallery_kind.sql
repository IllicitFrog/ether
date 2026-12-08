-- The pictures space kind is renamed to gallery: it now carries videos too,
-- and the name describes the media experience rather than one file type.

UPDATE spaces SET kind = 'gallery' WHERE kind = 'pictures';
