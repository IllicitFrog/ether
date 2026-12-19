-- The group owner is a member of their own group. Until now ownership lived
-- only on groups.owner_id, so every membership lookup skipped the owner:
-- shares made through the group never reached them, access checks refused
-- them, and notifications missed them. One data-level invariant instead of a
-- special case in every consumer.
INSERT INTO group_members (group_id, user_id)
SELECT g.id, g.owner_id FROM groups g
WHERE NOT EXISTS (SELECT 1 FROM group_members m
                  WHERE m.group_id = g.id AND m.user_id = g.owner_id);
