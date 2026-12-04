#include "UiEditor.h"

#include <array>

namespace
{
    constexpr int kNameDefault = 11, kNameMin = 9;
    constexpr int kValueDefault = 11, kValueMin = 9;
    constexpr int kHeaderDefault = 12, kHeaderMin = 10;
    constexpr int kComboDefault = 22, kComboMin = 16;

    // Outer margin. At 800x450 the fixed dial zone and the spectrograph floor
    // use the full width, so there is no horizontal margin to give away.
    constexpr int kPadX          = 0;
    constexpr int kPadV          = 7;
    // Gap between the waveform, the spectrograph and the dial zone.
    constexpr int kGap           = 5;
    // Minimum distance from every control to its card border and to every
    // other control.
    constexpr int kControlSpacing = 5;
    constexpr int kCardPadBottom  = 5;   // card border below the last cell
    constexpr int kSpecSafety     = 3;   // extra px above the 13 % floor
    constexpr int kToggleHeight   = 22;
    constexpr int kComboMax       = 24;

    constexpr int kHeaderH      = 24;
    constexpr int kWaveAbsMinH  = 64;    // waveform floor at 800x450

    // Standard tier
    // diameters 96 / 62 / 48 (small = hero / 2 exactly). They are the minimum
    // visual size, not a fixed-zone constraint: all three are >= 48 px and the
    // dials never shrink below the small tier.
    constexpr int kHeroKnob  = 96;
    constexpr int kLargeKnob = 62;
    constexpr int kSmallKnob = 48;

    int lerpSize (int lo, int hi, float t)
    {
        return juce::roundToInt ((float) lo + ((float) hi - (float) lo) * t);
    }

    // The eight visible functional groups, in column order:
    // columns 0..3 are packed left -> right. Each inner vector is one control
    // column inside the card; each cell in it is stacked vertically.
    struct GroupDef
    {
        const char* id;
        const char* title;
        std::vector<std::vector<const char*>> columns;
    };

    // Four columns of two cards. Every column starts with one of the four hero
    // cards so the hero dials share one baseline. The cards are packed edge to
    // edge: there is no gap between two cards in a column or between columns.
    //
    // Each card's inner control columns are stacked to keep the fixed dial
    // zone inside the 800x450 width without shrinking a dial below its tier.
    const std::array<GroupDef, 8> kGroupDefs {{
        // Speed is the hero; Release shares its column. The next column
        // carries the Hold dial with Interpolation directly below it, then the
        // Pluck dial and its Highs choice: they sit beside Release (their rows
        // overlap) without adding a fifth control column to the card.
        { "group_motion", "MOTION",
          { { "speed", "release" },
            { "timeQuant", "interpolationMode", "pluckAmount", "pluckCurve" } } },
        { "group_comb", "COMB",
          { { "combSweep" }, { "combNotches" }, { "combRate" } } },

        // Refractor is the hero and owns the first column; Pitch and the Grid
        // dial share the second column, so the card stays short enough to pair
        // with TEXTURE.
        { "group_tonal", "TONAL",
          { { "refractor" }, { "pitch", "pitchQuant" } } },
        // Formant and Residual share a column; Phase Decorr keeps its own. The
        // three controls stay one row shorter than three side-by-side columns.
        { "group_texture", "TEXTURE",
          { { "formantSemis", "residual" }, { "phaseDecorrelation" } } },

        // The hero Blur Amount owns one column; Width and Tension stack beside
        // it. ENGINE (below) is the tallest card, so BLUR is the shorter one.
        { "group_blur", "BLUR",
          { { "blurAmount" }, { "blurWidth", "blurTension" } } },
        // Engine settings and the output stage share one card. Enabled is the
        // first cell (a toggle needs a header/label gap above it); the remaining
        // controls balance the two columns so the card is not taller than needed.
        { "group_engine", "ENGINE",
          { { "enabled", "bankSize", "fftSize", "mix", "freeRunning" },
            { "hopSize", "seed", "gain" } } },

        // The id stays group_spectral; the header is AMPLITUDE because the card
        // is the spectral gate, balance and tilt. Cutoff is the hero.
        { "group_spectral", "AMPLITUDE",
          { { "cutoff", "balance" }, { "spectralTilt", "sineLimiterThreshold" } } },
        { "group_clone", "CLONE",
          { { "cloneAmount" }, { "cloneShift" }, { "cloneSpread" } } },
    }};

    // Column 0: motion/comb, column 1: tonal/texture, column 2: blur/engine,
    // column 3: amplitude/clone.
    constexpr int kColumnStart[] = { 0, 2, 4, 6, 8 };

    bool isHeroGroup (const juce::String& id)
    {
        return id == "group_motion" || id == "group_tonal"
            || id == "group_blur" || id == "group_spectral";
    }
}

int SpectralStretchEditor::knobSizeFor (Tier tier) const
{
    // Standard tier diameters, independent of the window size. They
    // are the minimum sizes (small = 48 px, >= the hard 48 px floor).
    switch (tier)
    {
        case Tier::hero:   return kHeroKnob;
        case Tier::large:  return kLargeKnob;
        case Tier::small:  return kSmallKnob;
    }
    return kSmallKnob;
}

int SpectralStretchEditor::nameHeight() const
{
    return lerpSize (kNameMin, kNameDefault, knobScale);
}

int SpectralStretchEditor::valueHeight() const
{
    return lerpSize (kValueMin, kValueDefault, knobScale);
}

int SpectralStretchEditor::headerHeight() const
{
    return lerpSize (kHeaderMin, kHeaderDefault, knobScale);
}

int SpectralStretchEditor::comboTallHeight() const
{
    return lerpSize (kComboMin, kComboDefault, knobScale);
}

void SpectralStretchEditor::buildLayout()
{
    for (const auto& def : kGroupDefs)
    {
        auto* card = groupCards.add (new UiGroupCard (def.id, def.title));
        card->setHeroGroup (isHeroGroup (def.id));
        dialZone.addAndMakeVisible (*card);

        Group group;
        group.card = card;
        for (const auto& column : def.columns)
        {
            CellColumn cells;
            for (const char* id : column)
                cells.push_back (buildControl (id, *card));
            group.columns.push_back (std::move (cells));
        }
        groups.push_back (std::move (group));
    }
}

void SpectralStretchEditor::layoutCell (Cell& cell, juce::Rectangle<int> r)
{
    const int nameH  = nameHeight();
    const int valueH = valueHeight();

    if (auto* slider = dynamic_cast<juce::Slider*> (cell.control))
    {
        const int knob = knobSizeFor (cell.tier);
        const int contentH = nameH + knob + valueH;
        const int y = r.getY() + juce::jmax (0, (r.getHeight() - contentH) / 2);

        if (cell.name != nullptr)
            cell.name->setBounds (r.getX() + 1, y, juce::jmax (1, r.getWidth() - 2), nameH);

        slider->setBounds (r.getCentreX() - knob / 2, y + nameH, knob, knob);

        if (cell.value != nullptr)
            cell.value->setBounds (r.getX() + 1, y + nameH + knob,
                                   juce::jmax (1, r.getWidth() - 2), valueH);
    }
    else if (auto* toggle = dynamic_cast<juce::ToggleButton*> (cell.control))
    {
        toggle->setBounds (r.getX() + 2, r.getCentreY() - kToggleHeight / 2,
                           juce::jmax (20, r.getWidth() - 4), kToggleHeight);
    }
    else if (cell.control != nullptr)
    {
        const int controlWidth = juce::jmax (20, r.getWidth() - 8);
        const int comboHeight = juce::jlimit (16, kComboMax,
                                              r.getHeight() - nameH - 2);
        const int contentH = nameH + comboHeight;
        const int y = r.getY() + juce::jmax (0, (r.getHeight() - contentH) / 2);

        if (cell.name != nullptr)
            cell.name->setBounds (r.getX() + 1, y, juce::jmax (1, r.getWidth() - 2), nameH);

        cell.control->setBounds (r.getCentreX() - controlWidth / 2,
                                 y + nameH, controlWidth, comboHeight);
    }
}

int SpectralStretchEditor::cellHeightFor (const Cell& cell) const
{
    if (dynamic_cast<juce::ToggleButton*> (cell.control) != nullptr)
        return kToggleHeight;

    if (dynamic_cast<juce::Slider*> (cell.control) != nullptr)
        return nameHeight() + knobSizeFor (cell.tier) + valueHeight();

    return nameHeight() + comboTallHeight();
}

int SpectralStretchEditor::cellWidthFor (const Cell& cell) const
{
    if (dynamic_cast<juce::ComboBox*> (cell.control) != nullptr)
    {
        // Fixed compact closed-box widths keep the card grid independent of
        // the host font metrics, so the fixed dial zone cannot grow on a
        // different Linux font. Interpolation carries the longest label.
        return cell.id == "interpolationMode" ? 68 : 64;
    }

    if (dynamic_cast<juce::ToggleButton*> (cell.control) != nullptr)
        return 84;   // fixed cell: the tick box + "FREE RUN" always fit

    // Slider columns are knob-bound. The name label may be condensed to fit
    // (see minimumHorizontalScale in buildControl), so a wide system font
    // cannot widen the zone.
    return knobSizeFor (cell.tier);
}

int SpectralStretchEditor::cellInsetLeft (const Cell& cell, int columnWidth) const
{
    if (cell.control == nullptr)
        return 0;

    if (dynamic_cast<juce::ToggleButton*> (cell.control) != nullptr)
        return 2;   // layoutCell: x + 2, width - 4

    const int controlWidth = dynamic_cast<juce::Slider*> (cell.control) != nullptr
                           ? knobSizeFor (cell.tier)
                           : juce::jmax (20, columnWidth - 8);
    return juce::jmax (0, columnWidth / 2 - controlWidth / 2);
}

int SpectralStretchEditor::cellInsetRight (const Cell& cell, int columnWidth) const
{
    if (cell.control == nullptr)
        return 0;

    const int controlWidth = dynamic_cast<juce::ToggleButton*> (cell.control) != nullptr
                           ? juce::jmax (20, columnWidth - 4)
                           : dynamic_cast<juce::Slider*> (cell.control) != nullptr
                               ? knobSizeFor (cell.tier)
                               : juce::jmax (20, columnWidth - 8);
    return juce::jmax (0, columnWidth - cellInsetLeft (cell, columnWidth) - controlWidth);
}

int SpectralStretchEditor::columnInsetLeft (const CellColumn& column, int columnWidth) const
{
    int inset = 1000000;
    for (const auto& cell : column)
        inset = juce::jmin (inset, cellInsetLeft (cell, columnWidth));
    return inset == 1000000 ? 0 : inset;
}

int SpectralStretchEditor::columnInsetRight (const CellColumn& column, int columnWidth) const
{
    int inset = 1000000;
    for (const auto& cell : column)
        inset = juce::jmin (inset, cellInsetRight (cell, columnWidth));
    return inset == 1000000 ? 0 : inset;
}

int SpectralStretchEditor::groupPadLeft (const Group& group) const
{
    if (group.columns.empty())
        return kControlSpacing;
    const auto& first = group.columns.front();
    return juce::jmax (0, kControlSpacing
                             - columnInsetLeft (first, columnWidth (first)));
}

int SpectralStretchEditor::groupPadRight (const Group& group) const
{
    if (group.columns.empty())
        return kControlSpacing;
    const auto& last = group.columns.back();
    return juce::jmax (0, kControlSpacing
                             - columnInsetRight (last, columnWidth (last)));
}

int SpectralStretchEditor::groupColumnGap (const Group& group) const
{
    if (group.columns.size() < 2)
        return 0;

    int gap = 0;
    for (size_t c = 1; c < group.columns.size(); ++c)
    {
        const auto& left = group.columns[c - 1];
        const auto& right = group.columns[c];
        gap = juce::jmax (gap,
                          kControlSpacing
                              - columnInsetRight (left, columnWidth (left))
                              - columnInsetLeft (right, columnWidth (right)));
    }
    return juce::jmax (0, gap);
}

int SpectralStretchEditor::columnWidth (const CellColumn& column) const
{
    int w = 0;
    for (const auto& cell : column)
    {
        w = juce::jmax (w, cellWidthFor (cell));
    }
    return w;
}

int SpectralStretchEditor::columnMinWidth (const CellColumn& column) const
{
    int w = 0;
    for (const auto& cell : column)
    {
        const int knob = dynamic_cast<juce::ToggleButton*> (cell.control) != nullptr
                       ? 24
                       : dynamic_cast<juce::ComboBox*> (cell.control) != nullptr
                           ? 56
                           : knobSizeFor (cell.tier);
        w = juce::jmax (w, knob);
    }
    return w;
}

int SpectralStretchEditor::columnContentHeight (const CellColumn& column) const
{
    int h = 0;
    for (const auto& cell : column)
        h += cellHeightFor (cell);
    return h;
}

int SpectralStretchEditor::groupContentWidth (const Group& group) const
{
    int w = 0;
    for (const auto& column : group.columns)
        w += columnWidth (column);
    return w;
}

int SpectralStretchEditor::groupContentHeight (const Group& group) const
{
    int h = 0;
    for (const auto& column : group.columns)
        h = juce::jmax (h, columnContentHeight (column));
    return h;
}

int SpectralStretchEditor::groupCardWidth (const Group& group) const
{
    const int numColumns = (int) group.columns.size();
    return groupPadLeft (group) + groupPadRight (group)
         + juce::jmax (0, numColumns - 1) * groupColumnGap (group)
         + groupContentWidth (group);
}

int SpectralStretchEditor::groupCardHeight (const Group& group) const
{
    // The header owns the top of the card; the bottom pad keeps a toggle or a
    // combo on the last row at least kCardPadBottom from the card border.
    return headerHeight() + kCardPadBottom + groupContentHeight (group);
}

void SpectralStretchEditor::layoutGroup (Group& group, juce::Rectangle<int> cardBounds,
                                         bool topAlign)
{
    auto* card = group.card;
    card->setHeaderHeight (headerHeight());
    card->setBounds (cardBounds);

    auto content = card->getLocalBounds()
                       .withTrimmedTop (headerHeight())
                       .withTrimmedBottom (kCardPadBottom);
    content = content.withTrimmedLeft (groupPadLeft (group))
                     .withTrimmedRight (groupPadRight (group));
    if (content.getWidth() <= 0 || content.getHeight() <= 0)
        return;

    const int numColumns = (int) group.columns.size();
    if (numColumns <= 0)
        return;

    const int columnGap = groupColumnGap (group);
    const int gaps = juce::jmax (0, numColumns - 1) * columnGap;

    std::vector<int> widths ((size_t) numColumns, 0);
    std::vector<int> minWidths ((size_t) numColumns, 0);
    int natural = 0;
    for (int c = 0; c < numColumns; ++c)
    {
        widths[(size_t) c] = columnWidth (group.columns[(size_t) c]);
        minWidths[(size_t) c] = columnMinWidth (group.columns[(size_t) c]);
        natural += widths[(size_t) c];
    }

    // The card owns its full column width: distribute extra space between the
    // internal control columns (controls stay centred in their share). The
    // per-card column gap is reserved first, so no two controls can ever be
    // closer than kControlSpacing.
    int extra = content.getWidth() - gaps - natural;
    if (extra >= 0)
    {
        const int each = extra / numColumns;
        for (auto& w : widths)
            w += each;
        widths.back() += extra - each * numColumns;
    }
    else
    {
        // Never let a card overflow its column: give back the surplus
        // proportionally while keeping each control column at knob width.
        int deficit = -extra;
        const auto reduce = [&] ()
        {
            bool progress = false;
            for (int c = 0; c < numColumns && deficit > 0; ++c)
            {
                if (widths[(size_t) c] > minWidths[(size_t) c])
                {
                    --widths[(size_t) c];
                    --deficit;
                    progress = true;
                }
            }
            return progress;
        };
        while (deficit > 0 && reduce()) {}
    }

    int x = content.getX();
    for (int c = 0; c < numColumns; ++c)
    {
        auto& column = group.columns[(size_t) c];
        const int colW = juce::jmax (1, widths[(size_t) c]);

        // The hero row is top-aligned, so all four hero dials share one
        // baseline; a card below it centres its cells in the stretched space,
        // which reads as deliberate padding rather than a dead strip.
        const int contentH = columnContentHeight (column);
        const int spare = juce::jmax (0, content.getHeight() - contentH);
        const int n = (int) column.size();
        const int gapV = n > 0 ? spare / (topAlign ? n : n + 1) : 0;
        int y = content.getY() + (topAlign ? 0 : gapV);

        for (auto& cell : column)
        {
            const int h = cellHeightFor (cell);
            layoutCell (cell, { x, y, colW, h });
            y += h + gapV;
        }
        x += colW + columnGap;
    }
}

//==============================================================================
void SpectralStretchEditor::prepareCellMetrics()
{
    // Standard cell metrics at every window size: the three dial tiers and the
    // readable minimum text size. The dial zone itself is sized from these
    // metrics once, so the same compact layout is used at every resolution.
    knobScale = 0.0f;
    for (auto* combo : combos)
        if (combo != nullptr)
        {
            combo->getProperties().set ("fontHeight", 9.5);
            combo->resized();
        }
}

int SpectralStretchEditor::dialZoneNaturalWidth() const
{
    if (groups.empty())
        return 0;

    constexpr int kNumColumns = 4;
    int total = 0;
    for (int c = 0; c < kNumColumns; ++c)
    {
        int columnW = 0;
        for (int g = kColumnStart[c]; g < kColumnStart[c + 1]; ++g)
            columnW = juce::jmax (columnW, groupCardWidth (groups[(size_t) g]));
        total += columnW;
    }
    return total;
}

int SpectralStretchEditor::dialZoneNaturalHeight() const
{
    if (groups.empty())
        return 0;

    constexpr int kNumColumns = 4;
    int total = 0;
    for (int c = 0; c < kNumColumns; ++c)
    {
        int columnH = 0;
        for (int g = kColumnStart[c]; g < kColumnStart[c + 1]; ++g)
            columnH += groupCardHeight (groups[(size_t) g]);
        total = juce::jmax (total, columnH);
    }
    return total;
}

// The dial zone is a fixed rectangle: its width and height are the natural
// size of the four card columns, measured from the standard cell metrics. The
// card widths use fixed combo/toggle cells and knob-bound slider columns, so
// they do not depend on the host font. The width is additionally capped by the
// reserved spectrograph floor (13 % of the width plus a few px of headroom),
// which keeps the right display above its floor even if a future cell metric
// grows. The waveform (above) and the spectrograph (right) take the extra
// space; the zone size does not change with the window.
void SpectralStretchEditor::resized()
{
    prepareCellMetrics();

    const int W = getWidth();
    const int H = getHeight();
    const int leftX = kPadX;

    // Reserve the spectrograph floor (13 % of the editor width) plus a small
    // safety margin BEFORE sizing the dial zone. The zone is capped to the
    // width that is left over, so a wider host font can never push the
    // spectrograph under the floor. The cards' own widths are font-independent
    // (fixed combo/toggle cells, knob-bound slider columns), so the natural
    // zone fits the cap exactly at 800x450.
    const int specFloor = (13 * W + 99) / 100 + kSpecSafety;
    const int zoneCap = W - 2 * kPadX - kGap - specFloor;
    const int naturalZoneW = dialZoneNaturalWidth();
    const int zoneW = juce::jmax (1, juce::jmin (naturalZoneW, zoneCap));
    const int zoneH = juce::jmax (1, dialZoneNaturalHeight());

    // Header: product name on the left and the live engine status on the
    // right, spanning the waveform width.
    auto header = juce::Rectangle<int> (leftX, kPadV, zoneW, kHeaderH);
    titleLabel.setBounds (header.removeFromLeft (juce::jmin (320, header.getWidth() / 2)));
    statusLabel.setBounds (header);

    // Waveform above the dial zone (the whole-buffer display). It is the same
    // width as the zone (both keep their 5 px distance to the spectrograph) and
    // grows in height as the window grows.
    const int waveY = kPadV + kHeaderH;
    const int waveH = juce::jmax (1, H - kPadV - waveY - kGap - zoneH);
    jassert (waveH >= kWaveAbsMinH || H < 450);
    waveform.setBounds (leftX, waveY, zoneW, waveH);

    // The single bounded, scroll-free control region below the waveform.
    dialZone.setBounds (leftX, waveY + waveH + kGap, zoneW, zoneH);
    controlsArea = dialZone.getBounds();

    // Spectrograph: full-height right strip. All extra window width goes here,
    // so the waveform and zone keep their fixed left column.
    const int specX = leftX + zoneW + kGap;
    const int specW = W - kPadX - specX;
    jassert (specW >= specFloor);
    spectrograph.setBounds (specX, kPadV, juce::jmax (1, specW),
                            juce::jmax (1, H - 2 * kPadV));

    if (groups.empty())
        return;

    // The card packing is recomputed on every resize from the zone's
    // current bounds; it is a handful of rectangles per group (cheap, and the
    // paint path stays lock-free).
    layoutDialZone();
}

void SpectralStretchEditor::layoutDialZone()
{
    if (groups.empty())
        return;

    // The zone is exactly the cards' natural rectangle. Every column keeps its
    // natural width and the four columns sum to the zone width; the cards in a
    // column tile the full zone height, so the cards' union fills the zone and
    // adjacent card borders touch (0 px gap).
    const juce::Rectangle<int> area = dialZone.getLocalBounds();

    constexpr int kNumColumns = 4;
    int columnX[kNumColumns] = { 0, 0, 0, 0 };
    int columnW[kNumColumns] = { 0, 0, 0, 0 };
    int x = area.getX();
    for (int c = 0; c < kNumColumns; ++c)
    {
        int naturalW = 0;
        for (int g = kColumnStart[c]; g < kColumnStart[c + 1]; ++g)
            naturalW = juce::jmax (naturalW, groupCardWidth (groups[(size_t) g]));

        columnX[c] = x;
        columnW[c] = c == kNumColumns - 1 ? juce::jmax (1, area.getRight() - x)
                                          : naturalW;
        x += columnW[c];
    }

    for (int c = 0; c < kNumColumns; ++c)
    {
        std::vector<Group*> columnGroups;
        int totalHeight = 0;
        for (int g = kColumnStart[c]; g < kColumnStart[c + 1]; ++g)
        {
            columnGroups.push_back (&groups[(size_t) g]);
            totalHeight += groupCardHeight (groups[(size_t) g]);
        }

        const int n = (int) columnGroups.size();
        if (n <= 0)
            continue;

        // The first card of every column starts at the top of the zone, so the
        // four hero cards (always first) put the hero dials on one line. The
        // spare height goes to the last card, never to the hero card, so the
        // hero's own top-aligned cell keeps the same y at every size.
        const int extra = juce::jmax (0, area.getHeight() - totalHeight);
        int y = area.getY();
        for (int i = 0; i < n; ++i)
        {
            const int naturalH = groupCardHeight (*columnGroups[(size_t) i]);
            const int h = i == n - 1 ? naturalH + extra : naturalH;
            layoutGroup (*columnGroups[(size_t) i], { columnX[c], y, columnW[c], h }, i == 0);
            y += h;
        }
    }
}
