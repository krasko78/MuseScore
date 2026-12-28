/*
 * SPDX-License-Identifier: GPL-3.0-only
 * MuseScore-Studio-CLA-applies
 *
 * MuseScore Studio
 * Music Composition & Notation
 *
 * Copyright (C) 2021 MuseScore Limited and others
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "kraskotextformatter.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include "textedit.h"
#include "transaction/transaction.h"

#include "../dom/box.h"
#include "../dom/factory.h"
#include "../dom/page.h"
#include "../dom/score.h"
#include "../dom/utils.h"

#include "../rendering/iscorerenderer.h"

namespace mu::engraving {

namespace {

/*
 * Function textBlockPlainText: Return the visible characters from a text block
 * as plain text by joining its fragments. Do not add the block's line-ending
 * marker; callers need only the text within that row.
 */
String textBlockPlainText(const TextBlock& block)
{
    String text;
    for (const TextFragment& fragment : block.fragments()) {
        text += fragment.text;
    }
    return text;
}

/*
 * Function formatRangeDiffers: Report whether any character in the requested range
 * has a different value for the supported format property. Missing per-character formats are ignored.
 */
bool formatRangeDiffers(const TextBlock& block, FormatId id, const FormatValue& value, int start, int length)
{
    for (int column = start; column < start + length; ++column) {
        const CharFormat* format = block.formatAt(column);
        if (!format) {
            continue;
        }
        switch (id) {
        case FormatId::Bold:
            if (format->bold() != std::get<bool>(value)) {
                return true;
            }
            break;
        case FormatId::FontSize:
            if (format->fontSize() != std::get<double>(value)) {
                return true;
            }
            break;
        default:
            break;
        }
    }
    return false;
}

/*
 * Function setFormatIfNeeded: Apply a format to a range only when its current formatting differs.
 * Keeping unchanged ranges untouched avoids needless changes to the text and undo history.
 */
void setFormatIfNeeded(TextBlock& block, FormatId id, const FormatValue& value, int start, int length, bool& changed)
{
    if (length > 0 && formatRangeDiffers(block, id, value, start, length)) {
        block.changeFormat(id, value, start, length);
        changed = true;
    }
}

/*
 * Function replaceTextCharacter: Replace one user-visible column in a rich-text block.
 * Locate it across fragments so the surrounding fragments and their formatting remain intact.
 */
void replaceTextCharacter(TextBlock& block, int column, Char replacement)
{
    int currentColumn = 0;
    for (TextFragment& fragment : block.fragments()) {
        for (size_t index = 0; index < fragment.text.size(); ++index) {
            const Char current = fragment.text.at(index);
            if (current.isHighSurrogate()) {
                continue;
            }
            if (currentColumn == column) {
                fragment.text = fragment.text.left(index) + String(replacement) + fragment.text.mid(index + 1);
                return;
            }
            ++currentColumn;
        }
    }
}

/*
 * Function findMeasureRef: Find the terminating colon in an "m.N:" or "m.N-M:" measure reference.
 * This boundary is used to apply bold formatting to the reference.
 */
int findMeasureRef(const String& text, size_t start)
{
    size_t index = start;
    if (index + 1 >= text.size() || text.at(index) != u'm' || text.at(index + 1) != u'.')
        return -1;

    index += 2;
    const size_t digitsStart = index;
    while (index < text.size() && text.at(index) >= u'0' && text.at(index) <= u'9') {
        ++index;
    }
    if (index == digitsStart || index >= text.size())
        return -1;

    if (text.at(index) == u':')
        return static_cast<int>(index);

    if (text.at(index) != u'-' && text.at(index) != u'–') // normal dash (hyphen) and em dash
        return -1;

    ++index;
    const size_t secondDigitsStart = index;
    while (index < text.size() && text.at(index) >= u'0' && text.at(index) <= u'9') {
        ++index;
    }
    return index > secondDigitsStart && index < text.size() && text.at(index) == u':'
        ? static_cast<int>(index) : -1;
}

/*
 * Function textBlockWidth: Calculate the width of a text block.
 * Each fragment may use a different font.
 */
double textBlockWidth(const TextBlock& block, const TextBase* text, size_t columns)
{
    size_t currentColumn = 0;
    double width = 0.0;
    for (const TextFragment& fragment : block.fragments()) {
        size_t index = 0;
        size_t fragmentColumns = 0;
        while (index < fragment.text.size() && currentColumn + fragmentColumns < columns) {
            if (!fragment.text.at(index).isHighSurrogate()) {
                ++fragmentColumns;
            }
            ++index;
        }
        if (index > 0) {
            width += muse::draw::FontMetrics(fragment.font(text)).width(fragment.text.left(index));
        }
        currentColumn += fragmentColumns;
        if (currentColumn >= columns) {
            break;
        }
    }
    return width;
}

/*
 * Function textBlockColumnAt: Convert a UTF-16 index into the column coordinate used by TextCursor.
 * A surrogate pair represents one user-visible character and therefore contributes one column.
 */
size_t textBlockColumnAt(const String& text, size_t stringIndex)
{
    size_t columns = 0;
    for (size_t index = 0; index < stringIndex; ++index) {
        if (!text.at(index).isHighSurrogate()) {
            ++columns;
        }
    }
    return columns;
}

/*
 * Function replaceSpacedHyphens: Replace hyphens surrounded by spaces with en dashes.
 * Does not change the formatting of the containing text.
 */
void replaceSpacedHyphens(TextBlock& block, bool& changed)
{
    const String line = textBlockPlainText(block);
    for (size_t index = 1; index + 1 < line.size(); ++index) {
        if (line.at(index) == u'-' && line.at(index - 1) == u' ' && line.at(index + 1) == u' ') {
            replaceTextCharacter(block, static_cast<int>(textBlockColumnAt(line, index)), u'–');
            changed = true;
        }
    }
}

/*
 * Function formatLineMarkers: Normalize/format recognized headings, bullets, and subparagraph prefixes.
 */
void formatLineMarkers(TextBlock& block, TextCursor* cursor, double defaultFontSize, bool& changed)
{
    // Headings are recognized by their initial "**" or by their text matching known headings.
    // The "**" prefix is removed if present. Headings are bold and one point larger than
    // the default font size. Only the first character is made three points larger than the default
    // font size. This creates a small margin before the heading.
    String line = textBlockPlainText(block);
    if (line.startsWith(u"**")
            || line.isEqualIgnoreCase(u"Performances:")
            || line.isEqualIgnoreCase(u"Performances and resources:")
            || line.isEqualIgnoreCase(u"General tips:")
            || line.isEqualIgnoreCase(u"Pedaling:")
            || line.isEqualIgnoreCase(u"Fingering and other tips:")
            || line.isEqualIgnoreCase(u"Takeaways and challenges in this piece:")
            || line.isEqualIgnoreCase(u"Engraving challenges in this score:")) {
        String updatedLine = line;

        if (updatedLine.startsWith(u"**")) {
            updatedLine = updatedLine.mid(2).trimmed();
        }

        updatedLine = updatedLine.trimmed();
        updatedLine = updatedLine.left(1).toUpper() + updatedLine.mid(1).toLower();

        if (updatedLine != line) {
            const CharFormat* originalTextFormat = line.startsWith(u"**") ? block.formatAt(2) : block.formatAt(0);
            const String originalFontFamily = originalTextFormat ? originalTextFormat->fontFamily()
                                                                  : cursor->format()->fontFamily();
            const CharFormat originalCursorFormat = *cursor->format();
            block.remove(0, static_cast<int>(line.size()), cursor);
            cursor->format()->setFontFamily(originalFontFamily);
            block.insert(cursor, updatedLine);
            cursor->setFormat(originalCursorFormat);
            changed = true;
        }

        setFormatIfNeeded(block, FormatId::Bold, true, 0, static_cast<int>(block.columns()), changed);
        setFormatIfNeeded(block, FormatId::FontSize, defaultFontSize + 1.0, 0, static_cast<int>(block.columns()), changed);
        setFormatIfNeeded(block, FormatId::FontSize, defaultFontSize + 3.0, 0, std::min(1, static_cast<int>(block.columns())), changed);
        return;
    }

    // Bullets are recognized by their initial "*" or "•" followed by a space. The "*" is replaced
    // with "•". Bullets are two points larger than the default font size which creates a small margin
    // above the bullet's paragraph. The bullet itself is currently not bolded. If the bullet is
    // followed by a measure reference, the measure reference is bolded and set to the default font size.
    if (line.size() >= 2 && (line.at(0) == u'*' || line.at(0) == u'•') && line.at(1) == u' ') {
        if (line.at(0) != u'•') {
            replaceTextCharacter(block, 0, u'•');
            changed = true;
        }
        setFormatIfNeeded(block, FormatId::Bold, false, 0, 1, changed);
        setFormatIfNeeded(block, FormatId::FontSize, defaultFontSize + 2.0, 0, 1, changed);

        const int measureRef = findMeasureRef(line, 2);
        if (measureRef >= 0) {
            setFormatIfNeeded(block, FormatId::Bold, true, 1, measureRef, changed);
            setFormatIfNeeded(block, FormatId::FontSize, defaultFontSize, 1, measureRef, changed);
        }
        else {
            setFormatIfNeeded(block, FormatId::Bold, false, 1, 1, changed);
            setFormatIfNeeded(block, FormatId::FontSize, defaultFontSize, 1, 1, changed);
        }
        return;
    }

    // Subparagraphs are recognized by their initial ">" or "»" followed by a space. The ">" is replaced
    // with "»". The "»" subparagraph mark is set to the default font size and is not bolded. Subparagraph
    // marks are used to introduce new subtopics/subparagraphs within a bullet point.
    if (line.size() >= 2 && (line.at(0) == u'>' || line.at(0) == u'»') && line.at(1) == u' ') {
        if (line.at(0) != u'»') {
            replaceTextCharacter(block, 0, u'»');
            changed = true;
        }
        setFormatIfNeeded(block, FormatId::Bold, false, 0, 2, changed);
        setFormatIfNeeded(block, FormatId::FontSize, defaultFontSize, 0, 2, changed);
        return;
    }
}

/*
 * Function removeLeadingSpaces: Strip the initial ordinary spaces from a rich-text block.
 * Spaces may span multiple fragments, so update each fragment until all leading spaces are removed.
 */
void removeLeadingSpaces(TextBlock& block)
{
    const String text = textBlockPlainText(block);
    size_t spacesToRemove = 0;
    while (spacesToRemove < text.size() && text.at(spacesToRemove) == u' ') {
        ++spacesToRemove;
    }

    for (TextFragment& fragment : block.fragments()) {
        if (spacesToRemove == 0) {
            break;
        }
        size_t fragmentSpaces = 0;
        while (fragmentSpaces < fragment.text.size() && fragment.text.at(fragmentSpaces) == u' ') {
            ++fragmentSpaces;
        }
        const size_t removed = std::min(spacesToRemove, fragmentSpaces);
        fragment.text = fragment.text.mid(removed);
        spacesToRemove -= removed;
    }
}

/*
 * Function removeTrailingSpaces: Strip the trailing ordinary spaces from a rich-text block.
 * Spaces may span multiple fragments, so update each fragment until all trailing spaces are removed.
 * Preserve at least minimumColumnsToKeep columns, which lets callers retain required indentation.
 */
void removeTrailingSpaces(TextBlock& block, size_t minimumColumnsToKeep)
{
    const String text = textBlockPlainText(block);
    size_t spacesToRemove = 0;
    while (text.size() > minimumColumnsToKeep + spacesToRemove
        && text.at(text.size() - spacesToRemove - 1) == u' ') {
        ++spacesToRemove;
    }

    for (auto it = block.fragments().rbegin(); it != block.fragments().rend() && spacesToRemove > 0; ++it) {
        size_t fragmentSpaces = 0;
        while (fragmentSpaces < it->text.size() && it->text.at(it->text.size() - fragmentSpaces - 1) == u' ') {
            ++fragmentSpaces;
        }
        const size_t removed = std::min(spacesToRemove, fragmentSpaces);
        it->text = it->text.left(it->text.size() - removed);
        spacesToRemove -= removed;
    }
}

/*
 * Function isContinuationLine: Identify the supported continuation phrases in a text row.
 * This prevents continuation markers from being treated as regular content during frame cascading.
 */
bool isContinuationLine(const String& line)
{
    return line.contains(u"(continues on the next page)")
        || line.contains(u"(continued on the next page)")
        || line.contains(u"(continues from the previous page)")
        || line.contains(u"(continued from the previous page)");
}

/*
 * Function padOverflowWithSpaces: Makes a text block, that does not fit on the current line and needs
 * to be moved to the next line, have a three-space indent. Remove its previous leading spaces
 * and use a neutral non-bold, non-italic format for the padding.
 */
void padOverflowWithSpaces(TextBlock& overflow)
{
    CharFormat format;
    for (const TextFragment& fragment : overflow.fragments()) {
        if (!fragment.text.isEmpty()) {
            format = fragment.format;
            break;
        }
    }
    format.setBold(false);
    format.setItalic(false);

    const String overflowText = textBlockPlainText(overflow);
    size_t leadingSpaces = 0;
    while (leadingSpaces < overflowText.size() && overflowText.at(leadingSpaces) == u' ') {
        ++leadingSpaces;
    }

    size_t spacesToStrip = leadingSpaces;
    for (TextFragment& fragment : overflow.fragments()) {
        if (spacesToStrip == 0) {
            break;
        }
        size_t fragmentSpaces = 0;
        while (fragmentSpaces < fragment.text.size() && fragment.text.at(fragmentSpaces) == u' ') {
            ++fragmentSpaces;
        }
        const size_t removed = std::min(spacesToStrip, fragmentSpaces);
        fragment.text = fragment.text.mid(removed);
        spacesToStrip -= removed;
    }

    TextFragment paddingFragment(u"   ");
    paddingFragment.format = format;
    overflow.fragments().push_front(std::move(paddingFragment));
}

/*
 * Function isWordToKeepWithNext: Recognize English articles and similar small words as nonbreaking words.
 * Those will not be left alone at the end of a line.
 */
bool isWordToKeepWithNext(const String& line, size_t wordStart, size_t wordEnd)
{
    const String word = line.mid(wordStart, wordEnd - wordStart);
    return word.isEqualIgnoreCase(u"the") || word.isEqualIgnoreCase(u"(the")
        || word.isEqualIgnoreCase(u"a") || word.isEqualIgnoreCase(u"(a")
        || word.isEqualIgnoreCase(u"an") || word.isEqualIgnoreCase(u"(an") 
        || word.isEqualIgnoreCase(u"I") || word.isEqualIgnoreCase(u"(I");
}

/*
 * Function splitLineAtOverflow: Find the first word that pushes the line width beyond availableWidth
 * and split before it. If the preceding word is nonbreaking, move that word with
 * the overflowing content preserving formatting and EOL state.
 */
bool splitLineAtOverflow(TextBlock& block, const TextBase* text, double availableWidth,
                         TextCursor* cursor, TextBlock& nextBlock, size_t* splitColumnOut = nullptr)
{
    const String line = textBlockPlainText(block);
    size_t position = 0;
    bool hasPreviousWord = false;
    bool previousWordKeepsWithNext = false;
    size_t previousKeepRunStart = 0;
    while (position < line.size()) {
        while (position < line.size() && line.at(position).isSpace()) {
            ++position;
        }
        if (position == line.size()) {
            break;
        }

        const size_t wordStart = position;
        while (position < line.size() && !line.at(position).isSpace()) {
            const Char character = line.at(position++);
            if (character == u'-' || character == u'–') {
                break;
            }
        }
        const size_t wordEndColumn = textBlockColumnAt(line, position);
        if (hasPreviousWord && textBlockWidth(block, text, wordEndColumn) > availableWidth) {
            const size_t splitAt = previousWordKeepsWithNext ? previousKeepRunStart : wordStart;
            const size_t splitAtColumn = textBlockColumnAt(line, splitAt);
            if (splitAtColumn > 0 && splitAtColumn < block.columns()) {
                const bool originalEol = block.eol();
                nextBlock = block.split(static_cast<int>(splitAtColumn), cursor);
                block.setEol(true);
                nextBlock.setEol(originalEol);
                if (splitColumnOut) {
                    *splitColumnOut = splitAtColumn;
                }
                return true;
            }
            return false;
        }

        const bool currentWordKeepsWithNext = isWordToKeepWithNext(line, wordStart, position);
        if (!previousWordKeepsWithNext || !currentWordKeepsWithNext) {
            previousKeepRunStart = wordStart;
        }
        previousWordKeepsWithNext = currentWordKeepsWithNext;
        hasPreviousWord = true;
    }
    return false;
}

/*
 * Function prependTextBlock: Move an overflow prefix onto the front of the next indented line.
 * Remove duplicated padding and preserve rich-text fragments, inserting a formatted separator when needed.
 */
bool prependTextBlock(TextBlock& target, TextBlock& prefix)
{
    const String targetText = textBlockPlainText(target);
    if (targetText.size() < 3 || targetText.at(0) != u' ' || targetText.at(1) != u' ' || targetText.at(2) != u' ') {
        return false;
    }

    auto& targetFragments = target.fragments();
    auto& prefixFragments = prefix.fragments();
    if (prefixFragments.empty()) {
        return false;
    }

    removeLeadingSpaces(target);
    removeTrailingSpaces(prefix, 3);
    const auto targetStart = targetFragments.begin();
    CharFormat separatorFormat = prefixFragments.back().format;
    const bool needsSeparator = !textBlockPlainText(target).isEmpty() && !textBlockPlainText(prefix).isEmpty();

    targetFragments.splice(targetStart, prefixFragments);
    if (needsSeparator) {
        TextFragment separator(u" ");
        separator.format = separatorFormat;
        targetFragments.insert(targetStart, std::move(separator));
    }
    return true;
}

/*
 * Function appendIndentedTextBlock: Join an eligible indented continuation to its preceding line.
 * Return the resulting split boundary so wrapping can avoid undoing a join with the same boundary.
 */
bool appendIndentedTextBlock(TextBlock& target, TextBlock& continuation, size_t& joinBoundary)
{
    const String targetText = textBlockPlainText(target);
    const String continuationText = textBlockPlainText(continuation);
    if (continuationText.size() < 3 || continuationText.at(0) != u' ' || continuationText.at(1) != u' '
        || continuationText.at(2) != u' ' || (continuationText.size() > 3 && continuationText.at(3) == u' ')
        || isContinuationLine(continuationText)) {
        return false;
    }

    auto& targetFragments = target.fragments();
    auto& continuationFragments = continuation.fragments();
    if (continuationFragments.empty()) {
        return false;
    }

    removeTrailingSpaces(target, 0);
    removeLeadingSpaces(continuation);
    const bool needsSeparator = !textBlockPlainText(target).isEmpty() && !textBlockPlainText(continuation).isEmpty()
        && (targetText.size() < 2 || targetText.at(targetText.size() - 1) != u'-' || targetText.at(targetText.size() - 2) == u' ');
    joinBoundary = target.columns() + (needsSeparator ? 1 : 0);
    const bool finalEol = continuation.eol();
    CharFormat separatorFormat = targetFragments.empty() ? continuationFragments.front().format : targetFragments.back().format;
    if (needsSeparator) {
        TextFragment separator(u" ");
        separator.format = separatorFormat;
        targetFragments.push_back(std::move(separator));
    }
    targetFragments.splice(targetFragments.end(), continuationFragments);
    target.setEol(finalEol);
    return true;
}

/*
 * Function formatLinesAndWrap: Apply line-level rules and wrap text to the frame width.
 * Also cascade joins for indented rows, reverting a join if wrapping would restore
 * the exact old boundary. Indented rows start with 3 spaces and are the inner lines of
 * bulleted paragraphs, subparagraphs, etc. The latter are not indented.
 */
void formatLinesAndWrap(TextBase::LayoutData* layout, TextBase* text, double defaultFontSize, double availableWidth, bool& changed)
{
    const bool changedBeforeWrapping = changed;
    const std::vector<TextBlock> originalBlocks = layout->blocks;
    for (size_t row = 0; row < layout->blocks.size(); ++row) {
        TextBlock& block = layout->blocks[row];
        replaceSpacedHyphens(block, changed);
        formatLineMarkers(block, text->cursor(), defaultFontSize, changed);

        bool hasPendingJoin = false;
        size_t pendingJoinBoundary = 0;
        TextBlock blockBeforeJoin;
        TextBlock continuationBeforeJoin;
        bool changedBeforePendingJoin = changed;
        while (true) {
            TextBlock overflow;
            size_t splitColumn = 0;
            const size_t cursorRow = text->cursor()->row();
            const size_t cursorColumn = text->cursor()->column();
            if (splitLineAtOverflow(block, text, availableWidth, text->cursor(), overflow, &splitColumn)) {
                /* Keep the original line break when rewrapping would exactly undo a prior join. */
                if (hasPendingJoin && splitColumn == pendingJoinBoundary) {
                    block = std::move(blockBeforeJoin);
                    layout->blocks.insert(layout->blocks.begin() + static_cast<std::ptrdiff_t>(row + 1),
                                          std::move(continuationBeforeJoin));
                    changed = changedBeforePendingJoin;
                    text->cursor()->setRow(cursorRow);
                    text->cursor()->setColumn(cursorColumn);
                    break;
                }

                padOverflowWithSpaces(overflow);
                const bool mergedWithNextLine = row + 1 < layout->blocks.size()
                                                && prependTextBlock(layout->blocks[row + 1], overflow);
                if (!mergedWithNextLine) {
                    layout->blocks.insert(layout->blocks.begin() + static_cast<std::ptrdiff_t>(row + 1), std::move(overflow));
                }
                changed = true;
                break;
            }

            if (row + 1 >= layout->blocks.size()) {
                break;
            }
            const String continuationText = textBlockPlainText(layout->blocks[row + 1]);
            if (continuationText.size() < 3 || continuationText.at(0) != u' ' || continuationText.at(1) != u' '
                || continuationText.at(2) != u' ') {
                break;
            }
            changedBeforePendingJoin = changed;
            blockBeforeJoin = block;
            continuationBeforeJoin = layout->blocks[row + 1];
            formatLineMarkers(layout->blocks[row + 1], text->cursor(), defaultFontSize, changed);
            if (!appendIndentedTextBlock(block, layout->blocks[row + 1], pendingJoinBoundary)) {
                break;
            }
            hasPendingJoin = true;
            layout->blocks.erase(layout->blocks.begin() + static_cast<std::ptrdiff_t>(row + 1));
            changed = true;
        }
    }

    changed = changedBeforeWrapping || originalBlocks.size() != layout->blocks.size();
    if (!changed) {
        for (size_t row = 0; row < originalBlocks.size(); ++row) {
            if (originalBlocks[row] != layout->blocks[row] || originalBlocks[row].eol() != layout->blocks[row].eol()) {
                changed = true;
                break;
            }
        }
    }
}

/*
 * Function countLinesThatFit: Count consecutive rows whose combined laid-out bounds
 * fit within availableHeight. Stop at the first row that exceeds the frame. That
 * and later lines will be moved to the next frame. The first line may be partially
 * visible (but it is counted as fitting).
 */
size_t countLinesThatFit(const TextBase::LayoutData* layout, double availableHeight)
{
    double top = std::numeric_limits<double>::max();
    double bottom = std::numeric_limits<double>::lowest();
    size_t fittingRows = 0;
    for (const TextBlock& block : layout->blocks) {
        const RectF& bounds = block.boundingRect();
        top = std::min(top, block.y() + bounds.top());
        bottom = std::max(bottom, block.y() + bounds.bottom());
        if (bottom - top > availableHeight) {
            break;
        }
        ++fittingRows;
    }
    return fittingRows;
}

/*
 * Function makeContinuationLine: Create the italic page-continuation marker at the frame's default font size.
 * Leave its EOL unset so parsing cannot create a blank line after this required final line
 * at the bottom of the frame when the content continues on the next page in the next frame.
 */
TextBlock makeContinuationLine(const TextBase* text, double defaultFontSize)
{
    TextBlock continuation;

    const String leadingSpaces = u"                                                                                             ";
    const String trailingSpaces = u"                                                                                              ";
    TextFragment continuationFragment(leadingSpaces + u"(continues on the next page)" + trailingSpaces);

    CharFormat continuationFormat;
    continuationFormat.setFontFamily(text->propertyDefault(Pid::FONT_FACE).value<String>());
    continuationFormat.setFontSize(defaultFontSize);
    continuationFormat.setStyle(FontStyle::Italic);

    continuationFragment.format = continuationFormat;
    continuation.fragments().push_back(continuationFragment);
    continuation.setEol(false);
    return continuation;
}

/*
 * Function extractOverflowText: Return the selected row range as rich text, including its formatting.
 * Save and restore cursor and selection coordinates because extraction temporarily moves the cursor.
 */
String extractOverflowText(TextBase* text, size_t firstRow, size_t lastRow)
{
    TextCursor* cursor = text->cursor();
    const size_t originalRow = cursor->row();
    const size_t originalColumn = cursor->column();
    const size_t originalSelectLine = cursor->selectLine();
    const size_t originalSelectColumn = cursor->selectColumn();
    cursor->setSelectLine(firstRow);
    cursor->setSelectColumn(0);
    cursor->setRow(lastRow);
    cursor->setColumn(cursor->curLine().columns());
    const String extractedText = cursor->selectedText(true);
    cursor->clearSelection();
    const TextBase::LayoutData* layout = text->ldata();
    if (layout && !layout->blocks.empty()) {
        const size_t row = std::min(originalRow, layout->blocks.size() - 1);
        cursor->setRow(row);
        cursor->setColumn(std::min(originalColumn, cursor->curLine().columns()));
        const size_t selectRow = std::min(originalSelectLine, layout->blocks.size() - 1);
        cursor->setSelectLine(selectRow);
        cursor->setSelectColumn(std::min(originalSelectColumn, layout->blocks[selectRow].columns()));
    }
    return extractedText;
}

/*
 * Function frameHasContinuationMarker: Ensure the text has current layout, then inspect
 * its final row for a continuation marker. The marker must be last so frame cascading
 * does not mistake it for content to move forward.
 */
bool frameHasContinuationMarker(TextBase* text)
{
    const TextBase::LayoutData* layout = text->ldata();
    if (!layout || layout->layoutInvalid) {
        text->renderer()->layoutItem(text);
        layout = text->ldata();
    }
    return layout && !layout->blocks.empty() && isContinuationLine(textBlockPlainText(layout->blocks.back()));
}

/*
 * Function frameContentWithoutContinuation: Return the frame's rich text
 * with its terminal continuation row removed. If no continuation marker exists,
 * preserve and return the complete original XML text unchanged.
 */
String frameContentWithoutContinuation(TextBase* text)
{
    const TextBase::LayoutData* layout = text->ldata();
    if (!layout || layout->layoutInvalid) {
        text->renderer()->layoutItem(text);
        layout = text->ldata();
    }
    if (!layout || layout->blocks.empty() || !frameHasContinuationMarker(text)) {
        return text->xmlText();
    }
    if (layout->blocks.size() == 1) {
        return String();
    }
    return extractOverflowText(text, 0, layout->blocks.size() - 2);
}

/*
 * Function richTextEquals: Compare two XML text values by their laid-out
 * rich-text blocks and EOL flags. Restore the element's original text,
 * layout, cursor, and selection before returning the comparison result.
 */
bool richTextEquals(TextBase* text, const String& firstText, const String& secondText)
{
    const String originalText = text->xmlText();
    const size_t originalRow = text->cursor()->row();
    const size_t originalColumn = text->cursor()->column();
    const size_t originalSelectLine = text->cursor()->selectLine();
    const size_t originalSelectColumn = text->cursor()->selectColumn();

    text->setXmlText(firstText);
    text->renderer()->layoutItem(text);
    const std::vector<TextBlock> firstBlocks = text->ldata()->blocks;

    text->setXmlText(secondText);
    text->renderer()->layoutItem(text);
    const std::vector<TextBlock> secondBlocks = text->ldata()->blocks;

    bool equal = firstBlocks.size() == secondBlocks.size();
    for (size_t row = 0; equal && row < firstBlocks.size(); ++row) {
        equal = firstBlocks[row] == secondBlocks[row] && firstBlocks[row].eol() == secondBlocks[row].eol();
    }

    text->setXmlText(originalText);
    text->renderer()->layoutItem(text);
    const TextBase::LayoutData* restoredLayout = text->ldata();
    if (restoredLayout && !restoredLayout->blocks.empty()) {
        const size_t row = std::min(originalRow, restoredLayout->blocks.size() - 1);
        text->cursor()->setRow(row);
        text->cursor()->setColumn(std::min(originalColumn, text->cursor()->curLine().columns()));
        const size_t selectRow = std::min(originalSelectLine, restoredLayout->blocks.size() - 1);
        text->cursor()->setSelectLine(selectRow);
        text->cursor()->setSelectColumn(std::min(originalSelectColumn, restoredLayout->blocks[selectRow].columns()));
    }
    return equal;
}

/*
 * Function replaceOverflowWithContinuation: Replace the non-fitting rows
 * with a continuation marker (line). Move the displaced rich text
 * to the caller and back the marker up as needed to keep it inside the frame.
 */
String replaceOverflowWithContinuation(TextBase::LayoutData* layout, TextBase* text, size_t fittingRows,
                                       double availableHeight, double defaultFontSize)
{
    const std::vector<TextBlock> originalBlocks = layout->blocks;
    size_t lastOverflowRow = originalBlocks.size() - 1;
    if (isContinuationLine(textBlockPlainText(originalBlocks.back()))) {
        --lastOverflowRow;
    }

    size_t continuationRow = fittingRows - 1;
    String overflowText;
    while (true) {
        layout->blocks = originalBlocks;
        if (lastOverflowRow >= continuationRow) {
            overflowText = extractOverflowText(text, continuationRow, lastOverflowRow);
        } else {
            overflowText.clear();
        }

        layout->blocks[continuationRow] = makeContinuationLine(text, defaultFontSize);
        layout->blocks.erase(layout->blocks.begin() + static_cast<std::ptrdiff_t>(continuationRow + 1), layout->blocks.end());
        text->cursor()->setRow(continuationRow);
        text->cursor()->setColumn(0);
        text->cursor()->clearSelection();
        text->renderer()->layoutItem(text);

        if (countLinesThatFit(layout, availableHeight) == layout->blocks.size() || continuationRow == 0) {
            return overflowText;
        }
        --continuationRow;
    }
}

struct FormattedFrameText {
    String originalXmlText;
    String formattedXmlText;
    String overflowText;
};

/*
 * Function formatFrameText: Apply line formatting and width wrapping,
 * then fit the result to one frame's height. Preserve the original XML
 * on the element while returning formatted XML and any extracted overflow separately.
 */
FormattedFrameText formatFrameText(TextBase* text, const String& inputXmlText, const String& originalXmlText,
                                   bool continuationExpected)
{
    FormattedFrameText result;
    result.originalXmlText = originalXmlText;
    text->setXmlText(inputXmlText);
    text->renderer()->layoutItem(text);

    TextBase::LayoutData* layout = text->mutldata();
    if (layout->blocks.empty()) {
        result.formattedXmlText = inputXmlText;
        text->setXmlText(originalXmlText);
        return result;
    }

    const double defaultFontSize = text->propertyDefault(Pid::FONT_SIZE).toReal();
    const double availableWidth = std::max(0.0, text->pageRectangle().width());
    const double availableHeight = std::max(0.0, text->pageRectangle().height());
    bool changed = false;

    formatLinesAndWrap(layout, text, defaultFontSize, availableWidth, changed);
    if (continuationExpected && (layout->blocks.empty()
                                 || !isContinuationLine(textBlockPlainText(layout->blocks.back())))) {
        if (!layout->blocks.empty()) {
            layout->blocks.back().setEol(true);
        }
        layout->blocks.push_back(makeContinuationLine(text, defaultFontSize));
        changed = true;
    }

    text->renderer()->layoutItem(text);
    layout = text->mutldata();
    const size_t fittingRows = countLinesThatFit(layout, availableHeight);
    if (fittingRows > 0 && fittingRows < layout->blocks.size()) {
        result.overflowText = replaceOverflowWithContinuation(layout, text, fittingRows, availableHeight, defaultFontSize);
        changed = true;
    }

    if (changed) {
        text->setTextInvalid();
        result.formattedXmlText = text->xmlText();
    } else {
        result.formattedXmlText = inputXmlText;
    }
    text->setXmlText(originalXmlText);
    return result;
}

/*
 * Function commitFormattedText: Add a text-property undo change when formatting
 * changed the serialized XML. Return false for identical XML so no redundant
 * undo command is created and score is not marked dirty.
 */
bool commitFormattedText(TextBase* text, const FormattedFrameText& formattedText)
{
    if (formattedText.formattedXmlText == formattedText.originalXmlText) {
        return false;
    }

    text->setXmlText(formattedText.originalXmlText);
    text->undoChangeProperty(Pid::TEXT, formattedText.formattedXmlText);
    return true;
}

/*
 * Function frameText: Find the FRAME-style text associated with a VBox, including
 * TBox-owned text. Return nullptr when the frame has no matching text element.
 */
TextBase* frameText(VBox* frame)
{
    if (frame->isTBox()) {
        TextBase* text = toTBox(frame)->text();
        if (text && text->textStyleType() == TextStyleType::FRAME) {
            return text;
        }
    }

    for (EngravingItem* element : frame->el()) {
        if (element->isTextBase()) {
            TextBase* text = toTextBase(element);
            if (text->textStyleType() == TextStyleType::FRAME) {
                return text;
            }
        }
    }
    return nullptr;
}

/*
 * Function createNextFrame: Insert a vertical frame after currentFrame
 * and add its default FRAME text. Let layout engine choose the destination page,
 * then size the new frame to that page's remaining height.
 */
VBox* createNextFrame(VBox* currentFrame)
{
    Score* score = currentFrame->score();
    Transaction* transaction = score->transactionManager()->currentTransaction();
    IF_ASSERT_FAILED(transaction) {
        return nullptr;
    }

    Score::InsertMeasureOptions options;
    options.needDeselectAll = false;
    options.cloneBoxToAllParts = false;
    MeasureBase* insertedFrame = score->insertBox(*transaction, ElementType::VBOX, currentFrame->next(), options);
    if (!insertedFrame) {
        return nullptr;
    }

    VBox* nextFrame = toVBox(insertedFrame);
    nextFrame->copyValues(toBox(currentFrame));
    nextFrame->setSizeIsSpatiumDependent(false);
    nextFrame->setAutoSizeEnabled(false);

    Text* frameText = Factory::createText(nextFrame, TextStyleType::FRAME);
    score->undoAddElement(frameText, false);

    const double defaultSpatium = score->style().defaultSpatium();
    if (defaultSpatium > 0.0) {
        for (int attempt = 0; attempt < 8; ++attempt) {
            score->doLayout();
            /* Use the page selected by natural layout before sizing the new frame. */
            Page* page = nextFrame->page();
            if (!page) {
                break;
            }

            const double availableHeight = std::max(0.0, page->height() - page->bm() - nextFrame->pagePos().y());
            const double heightInSpatiums = std::floor(availableHeight / defaultSpatium * 2.0) / 2.0;
            if (std::abs(nextFrame->boxHeight().val() - heightInSpatiums) < 0.001) {
                break;
            }
            nextFrame->setBoxHeight(Spatium(heightInSpatiums));
        }
        score->doLayout();
    }
    return nextFrame;
}

} // namespace

/*
 * Function formatKraskoText: Format an edited FRAME-style text element inside
 * a vertical frame. Rebalance content through the following frames, creating
 * more frames only when remaining text overflows.
 */
void formatKraskoText(TextBase* text)
{
    if (!text->ownershipParent() || !text->ownershipParent()->isVBox() || text->textStyleType() != TextStyleType::FRAME) {
        return;
    }

    Score* score = text->score();
    bool transactionStarted = false;
    // Function startTransactionIfNeeded: Open the formatter's undo command on the first actual change.
    // Deferring transaction creation avoids empty undo entries when formatting finds nothing to modify.
    auto startTransactionIfNeeded = [&]() {
        if (!transactionStarted) {
            score->startCmd(TranslatableString("undoableAction", "Format KRASKO text"));
            transactionStarted = true;
        }
    };

    VBox* currentFrame = toVBox(text->ownershipParent());
    TextBase* currentText = text;
    // Rebalance one frame at a time so overflow and available space cascade forward.
    while (currentFrame && currentText) {
        const String currentOriginalXml = currentText->xmlText();
        String currentInputXml = frameContentWithoutContinuation(currentText);
        MeasureBase* nextMeasureBase = currentFrame->next();
        VBox* nextFrame = nextMeasureBase && nextMeasureBase->isVBox() ? toVBox(nextMeasureBase) : nullptr;
        TextBase* nextText = nextFrame ? frameText(nextFrame) : nullptr;
        String nextOriginalXml;
        String nextInputXml;
        if (nextText) {
            nextOriginalXml = nextText->xmlText();
            nextInputXml = frameContentWithoutContinuation(nextText);
        }

        if (nextText && !nextInputXml.isEmpty()) {
            if (!currentInputXml.isEmpty()) {
                currentInputXml += u"\n";
            }
            currentInputXml += nextInputXml;
        }

        const bool continuationExpected = nextText && frameHasContinuationMarker(nextText);
        FormattedFrameText formattedText = formatFrameText(currentText, currentInputXml, currentOriginalXml, continuationExpected);
        const bool continuationAdded = !formattedText.overflowText.isEmpty()
                                       && formattedText.formattedXmlText.contains(u"(continues on the next page)")
                                       && !currentOriginalXml.contains(u"(continues on the next page)");
        const bool currentChanged = continuationAdded
                                    || !richTextEquals(currentText, formattedText.formattedXmlText, currentOriginalXml);
        const String nextTextAfterFormatting = formattedText.overflowText;
        const bool nextChanged = nextText && !richTextEquals(nextText, nextTextAfterFormatting, nextInputXml);
        const bool needsNewFrame = !nextText && !formattedText.overflowText.isEmpty();

        if (currentChanged || nextChanged || needsNewFrame) {
            startTransactionIfNeeded();
            commitFormattedText(currentText, formattedText);
            if (nextText && nextChanged) {
                nextText->undoChangeProperty(Pid::TEXT, nextTextAfterFormatting);
            }
        }

        if (nextText && !nextChanged) {
            break;
        }

        if (nextText) {
            currentFrame = nextFrame;
            currentText = nextText;
            continue;
        }

        if (!formattedText.overflowText.isEmpty()) {
            startTransactionIfNeeded();
            nextFrame = createNextFrame(currentFrame);
            if (!nextFrame) {
                score->transactionManager()->endTransaction(true);
                return;
            }
            nextText = frameText(nextFrame);
            nextText->undoChangeProperty(Pid::TEXT, formattedText.overflowText);
            currentFrame = nextFrame;
            currentText = nextText;
            continue;
        }

        break;
    }

    if (transactionStarted) {
        score->endCmd();
    }

    text->renderer()->layoutItem(text);
    const TextBase::LayoutData* finalLayout = text->ldata();
    if (finalLayout && !finalLayout->blocks.empty()) {
        text->cursor()->setRow(0);
        text->cursor()->setColumn(0);
        text->cursor()->clearSelection();
        text->cursor()->updateCursorFormat();
    }
}

} // namespace mu::engraving
