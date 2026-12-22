-- Reads the evidence of one acceptance run. It changes nothing and selects no payload, message,
-- address, key, digest or ID. Change only the two times. +08 is Taipei time.
with span as (
  select timestamptz '2000-01-01 00:00:00+08' as start_at,  -- one minute before the first door change
         timestamptz '2000-01-01 00:00:00+08' as end_at     -- when you stopped watching the phone
), transition as (
  select transition_id, row_number() over (order by created_at, transition_id) as ref,
    source, event_type, occurred_at, created_at
  from kumi_care.door_transition, span
  where created_at >= start_at and created_at < end_at
), observation as (
  select case gateway_id when 'gateway-a' then 'A' when 'gateway-b' then 'B' else 'other' end as board,
    observation.source, ref, observed_at, received_at
  from span, kumi_care.observation
  left join kumi_care.sensor_frame frame using (home_id, device_id, source, epoch, counter)
  left join transition on transition.transition_id = frame.transition_id
  where received_at >= start_at and received_at < end_at
), notification as (
  select kind, ref, status, accepted_at
  from span, kumi_care.notification
  left join transition using (transition_id)
  where notification.created_at >= start_at and notification.created_at < end_at
)
select json_build_object(
  'format', 1,
  'start', extract(epoch from start_at),
  'end', extract(epoch from end_at),
  'exported', extract(epoch from statement_timestamp()),
  'transitions', (select coalesce(json_agg(json_build_object(
    'ref', ref, 'source', source, 'state', event_type,
    'occurred', extract(epoch from occurred_at), 'created', extract(epoch from created_at)
  ) order by ref), '[]') from transition),
  'observations', (select coalesce(json_agg(json_build_object(
    'board', board, 'source', source, 'ref', ref,
    'observed', extract(epoch from observed_at), 'received', extract(epoch from received_at)
  ) order by received_at), '[]') from observation),
  'notifications', (select coalesce(json_agg(json_build_object(
    'kind', kind, 'ref', ref, 'status', status, 'accepted', extract(epoch from accepted_at)
  ) order by ref), '[]') from notification)
) as evidence
from span;
