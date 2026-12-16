"""Decode HFP capture and retirement without a peer identity or samples."""

import struct

RESULT = struct.Struct('<30IQ')
OUTAGES = 3
FIELDS = ('status', 'failure_detail', 'encrypted', 'bonded', 'connected', 'disconnected',
          'packets', 'loss_packets', 'samples', 'mean_absolute', 'tone_per_mille',
          'features', 'rate', 'voice_on', 'voice_off', 'captures', 'loss_markers', 'dropped',
          'first_mean_absolute', 'first_tone_per_mille', 'reconnects', 'outages', 'restored',
          *(f'outage_status_{i}' for i in range(OUTAGES)), *(f'outage_ms_{i}' for i in range(OUTAGES)),
          'extra_outages', 'elapsed_us')
WIDEBAND, VOICE = 1, 2    # SS_CLASSIC_HFP_WIDEBAND, SS_CLASSIC_HFP_VOICE_RECOGNITION
ANOTHER = 0x80            # classic_hfp.c: a second headset after the first is released
OUTAGE_ACCEPTED = 0x80000000   # classic_hfp.c: the gateway accepted the next connection
# The ends after which the gateway waits for the peer instead of paging
# (pages_after in apps/os/bluetooth-classic.c): the peer ended or refused the
# connection, or released the service level (SS_CLASSIC_PROFILE_*).
WAITS_AFTER = {0x05, 0x06, 0x13, 0x15, 0x18, 0x101, 0x103}


def decode(payload):
    result = dict(zip(FIELDS, RESULT.unpack(payload)))
    for i in range(OUTAGES):
        status = result[f'outage_status_{i}']
        result[f'outage_status_{i}'] = status & ~OUTAGE_ACCEPTED
        result[f'outage_accepted_{i}'] = int(bool(status & OUTAGE_ACCEPTED))
    return result


def failures(result, rate=None):
    """rate: the sample rate the peer's codec gives (16000 for mSBC, 8000 for CVSD); None accepts either."""
    if result['status']:
        return [f"HFP fixture status {result['status']} with detail {result['failure_detail']}."]
    rounds = 2 if result['reconnects'] == ANOTHER else 1
    reconnects = 0 if rounds == 2 else result['reconnects']
    captures = 2 if result['features'] & VOICE else rounds + reconnects
    # An unscripted outage the gateway recovered from is a pass; it adds a
    # connection when it ended one (extra_outages reports it).
    expected = dict(encrypted=rounds, bonded=rounds, disconnected=rounds, captures=captures,
                    outages=reconnects, samples=result['rate'] // 500 * 32)
    if result['features'] & VOICE:
        expected.update(voice_on=2)
    failures = [f'{field} was {result[field]}, expected {value}.'
                for field, value in expected.items() if result[field] != value]
    if rate is not None and result['rate'] != rate:
        failures.append(f"Audio ran at {result['rate']} Hz, expected {rate} Hz.")
    if result['connected'] < rounds + reconnects:
        failures.append(f"connected was {result['connected']}, expected at least {rounds + reconnects}.")
    if result['restored'] < reconnects:
        failures.append(f"{result['restored']} reconnections reused the link key, expected {reconnects}.")
    for i in range(min(reconnects, result['outages'])):
        status, accepted = result[f'outage_status_{i}'], result[f'outage_accepted_{i}']
        if not status:
            failures.append(f'Outage {i} was reported without its status.')
        elif accepted != (status in WAITS_AFTER):
            failures.append(f"After outage {i} (status {status:#x}) the gateway "
                            f"{'accepted the peer' if accepted else 'paged'}, expected it to "
                            f"{'wait for the peer' if status in WAITS_AFTER else 'page'}.")
    if result['features'] & VOICE and result['voice_off'] < 1:
        failures.append('The first activation did not end.')
    tones = [(result['mean_absolute'], result['tone_per_mille'])]
    if captures == 2:
        tones.append((result['first_mean_absolute'], result['first_tone_per_mille']))
    if not result['packets'] or any(mean < 16 or tone < 700 for mean, tone in tones):
        failures.append('Captured PCM does not match the peer tone.')
    return failures
