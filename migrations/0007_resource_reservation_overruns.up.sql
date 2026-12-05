-- Marks a byte reservation settled above what it reserved (ADR-0024).
--
-- A worker completion must fit its reservation, and one that does not is refused. A proven outcome
-- accepted by reconciliation, or usage a consumer reconciles, describes an effect that already
-- happened: it settles its actual size, and this column says it overran. The default is 0: every
-- settlement before this migration stayed within its reservation, the only kind the store could record.
ALTER TABLE activity_attempt_resource_reservations
ADD COLUMN overran integer not null default 0 check (overran in (0, 1));
