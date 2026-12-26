// SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#pragma once

#include "base/Log.h"

#include <QObject>

class OutputSchedulingTests : public QObject
{
  Q_OBJECT

private Q_SLOTS:
  void ordinaryInputOvertakesTrailingClipboard_data();
  void ordinaryInputOvertakesTrailingClipboard();
  void modifiedKeysRemainClipboardBarriers_data();
  void modifiedKeysRemainClipboardBarriers();
  void controlAndSelectionDoNotBlockHandoff();
  void pendingPasteAllowsMotionButKeepsFocus();
  void pendingPasteRespectsInputBoundaries_data();
  void pendingPasteRespectsInputBoundaries();
  void pendingPasteCoalescesMotionOnBusySocket();
  void pasteBurstIsBoundedAndBacksOff();
  void pasteThenLeaveDrainsOnSocketCompletion();
  void superAndShiftInsertPasteAccelerateMotionAndHandoff();
  void pasteThenLeaveYieldsOnSynchronousStreams();
  void pasteThenLeavePreservesClipboardGenerations();
  void disconnectDuringPasteDropsPendingHandoff();
  void heartbeatBypassesQueuedPasteBarrier();
  void bulkFeedWaitsForTimerWhileInputRemainsImmediate();
  void microphoneDoesNotTrapMotionBehindClipboard();
  void microphoneAcksBypassReverseTransferAndNoops();
  void bulkPacingAdaptsToPressureAndRecovers();
  void bulkPacingProtectsActiveInput();
  void rapidReentryDoesNotWaitForClipboardOrKeypress();
  void destructionCancelsBulkTimer();
  void terminationCancelsBulkTimer_data();
  void terminationCancelsBulkTimer();
  void inputKeepsRelativeOrderWhileOvertakingBulk();
  void reportsCompletionOnlyWhenAllScheduledOutputIsDrained();
  void reportsWriteErrorAfterOutputShutdown();
  void coalescesLargeBurstToOneFinalPosition();
  void coalescesMotionDuringLargeClipboardBacklog();
  void keepsLatestUnsentAbsolutePosition();
  void sendsOnePacketPerOutputCompletion();
  void prioritizesPositionBeforeTrailingClipboardPackets();
  void respectsControlBarriers_data();
  void respectsControlBarriers();
  void preservesClipboardBeforePasteKeys();
  void preservesDragMovesUntilEveryButtonIsReleased();
  void preservesRelativeMotion();
  void ignoresStaleAndRepeatedOutputCompletion();
  void closeCancelsPendingPackets();
  void shutdownOutputCancelsPendingPackets();
  void flushDrainsScheduledPacketsBeforeReturning();
  void outputFailureCancelsPendingPackets_data();
  void outputFailureCancelsPendingPackets();
  void unbufferedOutputPreservesImmediateOrder();
  void streamsHaveIndependentPendingPositions();
  void clipboardChunksAreBoundedAndTransfersStaySerialized();
  void largeClipboardUsesOneQueueEntryAndPreservesPaste();
  void clipboardCancellationReleasesPayload_data();
  void clipboardCancellationReleasesPayload();
  void clipboardFlushDrainsEmptyAndPartialTransfers();

private:
  Log m_log;
};
