#include "host.h"
#include <assert.h>
#include "switch.h"

int find_buffered(RecvState* rs, uint8_t seq){
    for(int i = 0; i < glb_sysconfig.window_size; i++){
        if (rs->buffer[i] != NULL && rs->buffer[i]->seq_num == seq){
            return i;
        }
    }
    return -1;
}

// Queue a cumulative ACK for dst saying I have everything through ack_num
static void send_ack(Host* host, uint8_t dst, uint8_t ack_num) {
    Frame* ack = calloc(1, sizeof(Frame));
    ack->remaining_msg_bytes = 0;
    ack->dst_id = dst;
    ack->src_id = host->id;
    ack->seq_num = ack_num;
    ack->frm_typ = FRAME_TYPE_ACK;
    ack->data_len = 0;
    ack->crc = 0;
    ack->crc = compute_crc8(convert_frame_to_char(ack));
    ll_append_node(&host->outgoing_frames_head, ack);
}

void handle_incoming_frames(Host* host) {
    // TODO: Suggested steps for handling incoming frames
    //    1) Dequeue the Frame from the host->incoming_frames_head
    //    2) Compute CRC of incoming frame to know whether it is corrupted
    //    3) If frame is corrupted, drop it and move on.
    //    4) Implement logic to check if the expected frame has come
    //    5) Implement logic to combine payload received from all frames belonging to a message
    //       and print the final message when all frames belonging to a message have been received.
    //    6) Implement the cumulative acknowledgement part of the sliding window protocol
    //    7) Append acknowledgement frames to the outgoing_frames_head queue
    // ACKs found here belong to the sender side; set them aside
    LLnode* ack_frames = NULL;

    while (ll_get_length(host->incoming_frames_head) > 0) {
        LLnode* node = ll_pop_node(&host->incoming_frames_head);
        Frame* inframe = node->value;
        free(node);

        // remove if corrupted
        if (compute_crc8(convert_frame_to_char(inframe)) != 0) {
            free(inframe);
            continue;
        }

        // store acks to append
        if (inframe->frm_typ == FRAME_TYPE_ACK) {
            ll_append_node(&ack_frames, inframe);
            continue;
        }

        uint8_t src = inframe->src_id;
        RecvState* rs = &host->recv_states[src];
        int offset = seq_num_diff(rs->lfr, inframe->seq_num);

        // check if inside window and not buffered
        if (offset >= 1 && offset <= glb_sysconfig.window_size && find_buffered(rs, inframe->seq_num) == -1){
            for (int i = 0; i < glb_sysconfig.window_size; i++){
                if(rs->buffer[i] == NULL){
                    rs->buffer[i] = inframe;
                    inframe = NULL;
                    break;
                }
            }

            int idx;
            while((idx = find_buffered(rs, (rs->lfr + 1))) != -1){
                Frame* next = rs->buffer[idx];
                rs->buffer[idx] = NULL;
                int needed = rs->msg_len + next->data_len + 1;
                if(needed > rs-> msg_cap){
                    int new_cap = (rs->msg_cap == 0) ? 64 : rs->msg_cap;
                    while(new_cap < needed){
                        new_cap *= 2;
                    }
                    rs->msg = realloc(rs->msg, new_cap);
                    rs->msg_cap= new_cap;
                }

                memcpy(rs->msg + rs->msg_len, next->data, next->data_len);
                rs->msg_len += next->data_len;
                rs->msg[rs->msg_len] = '\0';

                if(next->remaining_msg_bytes == 0){
                    printf("<RECV_%d>:[%s]\n", host->id, rs->msg);
                    rs->msg_len = 0;
                }

                rs->lfr = next->seq_num;
                free(next);
            }
        }

        send_ack(host, src, rs->lfr);

        free(inframe);
    }

    // Put the ACKs back for handle_incoming_acks() to process
    while (ll_get_length(ack_frames) > 0) {
        LLnode* node = ll_pop_node(&ack_frames);
        ll_append_node(&host->incoming_frames_head, node->value);
        free(node);
    }
}

void run_receivers() {
    int recv_order[glb_num_hosts]; 
    get_rand_seq(glb_num_hosts, recv_order); 

    for (int i = 0; i < glb_num_hosts; i++) {
        int recv_id = recv_order[i]; 
        handle_incoming_frames(&glb_hosts_array[recv_id]); 
    }
}