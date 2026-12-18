-- Direction marker for pair-request rows: outbound = this server initiated
-- the pairing (its pairing loop polls the row until approved); inbound rows
-- are the approver's mirror and are never polled.

ALTER TABLE federation_pair_requests ADD COLUMN outbound boolean NOT NULL DEFAULT false;
