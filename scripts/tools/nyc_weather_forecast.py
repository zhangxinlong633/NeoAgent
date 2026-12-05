#!/usr/bin/env python3
import json, os, sys, urllib.request
from datetime import datetime, timedelta, timezone

def main():
    try:
        args = json.loads(os.environ.get('NEO_TOOL_ARGS', '{}'))
    except Exception:
        args = {}
    question = args.get('question', '')
    # NYC coordinates
    lat, lon = 40.7128, -74.0060
    headers = {'User-Agent': 'neo-tool/1.0 (weather forecast)', 'Accept': 'application/geo+json'}
    try:
        req = urllib.request.Request(f'https://api.weather.gov/points/{lat},{lon}', headers=headers)
        with urllib.request.urlopen(req, timeout=20) as r:
            points = json.load(r)
        forecast_url = points['properties']['forecast']
        req2 = urllib.request.Request(forecast_url, headers=headers)
        with urllib.request.urlopen(req2, timeout=20) as r:
            forecast = json.load(r)
        periods = forecast['properties']['periods']
        # Determine tomorrow's date in US Eastern time (approximate via UTC-4/-5; use local date from periods)
        # NWS periods are ordered; find the daytime period whose start is tomorrow.
        # Use current date in America/New_York approximated by UTC-4 (EDT) or UTC-5 (EST).
        now_utc = datetime.now(timezone.utc)
        # Try both offsets and pick the one matching a period start date
        candidates = []
        for offset in (-4, -5):
            local_now = now_utc + timedelta(hours=offset)
            tomorrow = (local_now + timedelta(days=1)).date()
            candidates.append(tomorrow)
        chosen = None
        for p in periods:
            start = datetime.fromisoformat(p['startTime'])
            # startTime is ISO with offset
            pdate = start.date()
            if pdate in candidates and p.get('isDaytime'):
                chosen = p
                break
        if chosen is None:
            # fallback: first daytime period after today
            for p in periods:
                if p.get('isDaytime'):
                    chosen = p
                    break
        if chosen is None:
            print('Unable to retrieve tomorrow\'s forecast for New York City.')
            return
        name = chosen.get('name', 'Tomorrow')
        detailed = chosen.get('detailedForecast', '')
        temp = chosen.get('temperature')
        unit = chosen.get('temperatureUnit', 'F')
        wind = chosen.get('windSpeed', '')
        wind_dir = chosen.get('windDirection', '')
        print(f"New York City — {name}: {detailed}")
        if temp is not None:
            print(f"Temperature: {temp}°{unit}; Wind: {wind_dir} {wind}".strip())
    except Exception as e:
        print(f"Error fetching New York City forecast: {e}")

if __name__ == '__main__':
    main()

