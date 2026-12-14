-- Folders organize vault entries; folder names are sealed under the vault
-- key like everything else (the server never sees them in the clear).
-- Deleting a folder keeps its entries — they become unfiled.
CREATE TABLE vault_folders (
    id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
    vault_id uuid NOT NULL REFERENCES vaults (id) ON DELETE CASCADE,
    name_blob text NOT NULL,
    name_iv text NOT NULL,
    position int NOT NULL DEFAULT 0,
    created_at timestamptz NOT NULL DEFAULT now()
);

ALTER TABLE vault_items ADD COLUMN folder_id uuid REFERENCES vault_folders (id) ON DELETE SET NULL;
