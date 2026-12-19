#pragma once

// Adafruit_DS248x keeps one search state for the whole chip, so every new channel or retry must start it cleanly.
template <typename ResetSearchFn, typename SearchFn> bool resetAndSearchOneWire(ResetSearchFn resetSearch, SearchFn search)
{
    if (!resetSearch()) {
        return false;
    }
    return search();
}
