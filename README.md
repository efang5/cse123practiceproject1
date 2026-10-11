Name: Ethan Fang

PID: A17840169

## Overview

This program implements a sliding window protocol with selective retransmission and cumulative ACKs on top of the tritontalk network emulator. Each host acts as both a sender and a receiver. A message typed at the command line is split into 64-byte frames, each protected by a CRC-8 checksum. The sender keeps up to window_size frames in flight at once. The receiver buffers frames that arrive out of order, rebuilds the message in order, prints it once it is complete, and answers every valid data frame with a cumulative ACK. If a frame is not acknowledged within 100 ms, only that frame is resent.

## Frame Format

Each frame is a packed struct of exactly 64 bytes. The first five fields are required by the spec: remaining_msg_bytes (uint16_t) is the number of message bytes in the frames that come after this one, so a value of 0 marks the last frame of a message; dst_id (uint8_t) and src_id (uint8_t) are the destination and source host ids; and seq_num (uint8_t) is the frame's sequence number for a data frame, or the cumulative ACK number for an ACK. I added two fields: frm_typ (uint8_t) is FRAME_TYPE_DATA or FRAME_TYPE_ACK, because data frames and ACKs arrive in the same incoming queue, and data_len (uint8_t) is the number of valid bytes in the payload, because a full payload has no room for a null terminator. The payload is data (char[56]), and the last field is crc (uint8_t). To send a frame, crc is set to 0, compute_crc8 is run over the whole frame, and the result is stored in crc. A receiver runs compute_crc8 over the frame as it arrived and drops the frame if the result is not 0. The CRC has to be the last field for this check to come out to 0 on an intact frame. ACK frames carry a CRC as well.

## Sender (sender.c)

Each host stores next_seq_num and last_ack_recv (LAR) for every destination. Both are uint8_t, so sequence numbers wrap from 255 to 0 automatically. handle_input_cmds splits each command's message into chunks of at most 56 bytes, fills in every header field, assigns the next sequence number for that destination, computes the CRC, and adds the frames to the buffered queue. handle_outgoing_frames first resends any window frame whose timeout has been cleared. It then moves new frames from the buffered queue into empty window slots, as long as the frame's sequence number is within LAR+1 to LAR+window_size and it goes to the same destination as the frames already in flight. The window keeps the original frame, a copy is sent (because the switch frees what it sends), and each frame sent in the same call gets a timeout 10 ms later than the previous one. handle_incoming_acks drops corrupted frames, and for each valid ACK frees every window frame from LAR+1 up to the ACK number, then moves LAR forward. Old or duplicate ACKs are ignored. handle_timedout_frames sets a frame's timeout to NULL once it has expired, which marks it for resending. host_get_next_expiring_timeval returns the earliest pending timeout, so the host wakes up when a frame needs to be resent.

## Receiver (receiver.c)

For each sender, the receiver keeps a RecvState holding lfr (the last frame received in order), a buffer of window_size slots for frames that arrive early, and the message being rebuilt. handle_incoming_frames drops corrupted frames, sets aside any ACKs for the sender side, and passes data frames to handle_data_frame. If a frame falls inside the receive window (lfr+1 to lfr+window_size) and is not already buffered, it is stored. Then every frame that is now in order is handed to deliver_frame and lfr moves forward. deliver_frame adds the payload to the message buffer and prints the whole message once a frame with remaining_msg_bytes equal to 0 arrives. After every valid data frame, including duplicates, the receiver sends a cumulative ACK containing lfr, so a lost ACK is covered by the next one.

## Sequence Number Wraparound

Sequence numbers are uint8_t and wrap from 255 to 0. Every window comparison uses the provided seq_num_diff helper instead of < or >, so the windows still work across the wrap. Buffered frames are found by searching for their seq_num rather than indexing with seq_num % window_size, which would collide during the wrap for window sizes that don't divide 256, such as 3, 5 and 7.