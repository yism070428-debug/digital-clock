# Subway arrival setup

Set `SEOUL_SUBWAY_API_KEY` in the ignored local file `subway_config.h` to an
API key issued by Seoul Open Data Plaza. The station is set to `월계`; change
`SEOUL_SUBWAY_STATION_NAME` there if needed. Do not share or commit the API key.

The firmware polls Seoul's `realtimeStationArrival` endpoint every 25 seconds.
The LCD alternates between the clock/sensor screen and the subway screen every
5 seconds. The LCD output is filtered to printable ASCII.
