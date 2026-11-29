#include "Application/UseCases/ChatUseCase.hpp"
#include "Domain/ChatroomSequenceHandler.hpp"
#include "MessageBase.hpp"
#include "Domain/Messages/ChatMessage.hpp"
#include "Domain/Messages/ChatDeliveryMessage.hpp"
#include "Domain/Messages/ChatAckMessage.hpp"
#include "Domain/UserRepositoryHandler.hpp"
#include "Domain/ChatroomRepositoryHandler.hpp"
#include "Application/Interfaces/IMessageSender.hpp"
#include "Application/Interfaces/IDelayedTaskRunner.hpp"

ChatUseCase::ChatUseCase(
    std::shared_ptr<IMessageSender> message_sender,
    std::shared_ptr<UserRepositoryHandler> user_repository_handler,
    std::shared_ptr<ChatroomRepositoryHandler> chatroom_repository_handler,
    std::shared_ptr<ChatroomSequenceHandler> chatroom_sequence_handler,
    std::shared_ptr<IDelayedTaskRunner> delayed_task_runner,
    int max_resend_count
) : _message_sender(std::move(message_sender)),
    _user_repository_handler(std::move(user_repository_handler)),
    _chatroom_repository_handler(std::move(chatroom_repository_handler)),
    _chatroom_sequence_handler(std::move(chatroom_sequence_handler)),
    _delayed_task_runner(std::move(delayed_task_runner)),
    _max_resend_count(max_resend_count)
{
    if (!_message_sender || !_user_repository_handler || !_chatroom_repository_handler ||
        !_chatroom_sequence_handler || !_delayed_task_runner) {
        throw std::runtime_error("All dependencies must be non-null");
    }
    
    LOG_INFO("[ChatUseCase] ChatUseCase initialized with interface-based dependencies");
}

ChatUseCase::~ChatUseCase() {
    LOG_INFO("[ChatUseCase] shutting down!!");
}

// ==================== チャットメッセージ処理 ====================

DeliveryResult ChatUseCase::deliver_chat_message(const std::unique_ptr<ChatMessage>& chat_message) {
    DeliveryResult delivery_result = {};
    
    try {
        // シーケンス番号を採番
        std::uint64_t room_sequence = 0;
        if (!_chatroom_sequence_handler->increment_room_sequence(chat_message->get_room_id(), room_sequence)) {
            LOG_ERROR("[ChatUseCase] Failed to get room sequence for room ID: {}", chat_message->get_room_id());
            delivery_result.success = false;
            delivery_result.error_message = "Failed to get room sequence";
            return delivery_result;
        }
        
        // ChatDeliveryMessageを生成
        auto chat_delivery_message = std::make_unique<ChatDeliveryMessage>(
            chat_message->get_common_fields(),
            chat_message->get_message_id(),
            chat_message->get_room_id(),
            chat_message->get_sender_uid(),
            chat_message->get_content(),
            room_sequence
        );
        
        // ルームメンバーに配信
        const json& message_json = MessageBase::serialize_message<ChatDeliveryMessage>(chat_delivery_message);  
        delivery_result = _message_sender->deliver_to_room(
            message_json, 
            chat_message->get_room_id(), 
            chat_message->get_sender_uid()
        );
        delivery_result.room_sequence = room_sequence;
        if(delivery_result.success) {
            LOG_INFO("[ChatUseCase] Chat message delivered successfully. Message ID: {}, Room ID: {}, Sender UID: {}", 
                        chat_message->get_message_id(), chat_message->get_room_id(), chat_message->get_sender_uid());
        } else {
            LOG_ERROR("[ChatUseCase] Failed to deliver chat message. Message ID: {}, Room ID: {}, Sender UID: {}. Error: {}", 
                        chat_message->get_message_id(), chat_message->get_room_id(), chat_message->get_sender_uid(), delivery_result.error_message);
            // 配信に失敗した宛先への再送を予約する(待機でこのスレッドを塞がない)。
            // メッセージはこの後DBに保存されるため、再送が届かなくても
            // 受信者は次回のSIGNIN/SYNCで受け取れる
            this->schedule_message_resend(message_json, delivery_result.unsent_uids);
        }
        LOG_INFO("[ChatUseCase] Chat message delivered. Sent: {}, Failed: {}", 
                    delivery_result.sent_count, delivery_result.unsent_uids.size());
        
        return delivery_result;
        
    } catch (const std::exception& e) {
        handle_processing_error(e, "deliver_chat_message");
        delivery_result.success = false;
        delivery_result.error_message = e.what();
        return delivery_result;
    }
}

// チャットメッセージの確認応答処理
bool ChatUseCase::send_chat_acknowledgment(
    const std::unique_ptr<ChatMessage>& chat_message,
    const DeliveryResult& delivery_result,
    socket_t sender_socket
) {
    try {
        // 送信状態を決定
        ChatAckMessage::MessageSendStatus send_status;
        
        if (!delivery_result.success && !delivery_result.unsent_uids.empty()) {
            send_status = ChatAckMessage::MessageSendStatus::SEND_PARTIAL_SUCCESS;
        } else if (delivery_result.success) {
            send_status = ChatAckMessage::MessageSendStatus::SEND_SUCCESS;
        } else {
            send_status = ChatAckMessage::MessageSendStatus::SEND_FAILED;
        }
        
        // ChatAckMessageを生成
        auto chat_ack_message = std::make_unique<ChatAckMessage>(
            chat_message->get_common_fields(),
            chat_message->get_message_id(),
            send_status,
            chat_message->get_room_id(),
            delivery_result.unsent_uids,
            delivery_result.room_sequence
        );
        
        // シリアライズして送信
        json chat_ack_json = MessageBase::serialize_message(chat_ack_message);
        auto send_result = _message_sender->deliver_p2p(chat_ack_json, _user_repository_handler->get_uid_by_socket(sender_socket));
        
        if (send_result.success) {
            LOG_INFO("[ChatUseCase] Chat acknowledgment sent to sender (socket: {})", sender_socket);
        } else {
            LOG_ERROR("[ChatUseCase] Failed to send chat acknowledgment to sender (socket: {})", sender_socket);
        }
        
        return send_result.success;
        
    } catch (const std::exception& e) {
        handle_processing_error(e, "send_chat_acknowledgment");
        return false;
    }
}

// チャットメッセージの完全処理（処理→配信→確認応答）
bool ChatUseCase::process_chat_message(
    const json& original_json,
    socket_t sender_socket
) 
{
    
    try {
        LOG_INFO("[ChatUseCase] Processing chat message from socket: {}", sender_socket);
        // 1. JSONからChatMessageを生成
        auto chat_message = MessageBase::deserialize_message<ChatMessage>(original_json);
        if (!chat_message) {
            LOG_ERROR("[ChatUseCase] Failed to create ChatMessage instance from JSON");
            return false;
        }

        // なりすまし対策: payloadのsender_uidが、このソケットで実際に
        // 認証済みのuidと一致することを確認する
        const std::string authenticated_uid = _user_repository_handler->get_uid_by_socket(sender_socket);
        if (authenticated_uid.empty() || authenticated_uid != chat_message->get_sender_uid()) {
            LOG_WARNING("[ChatUseCase] sender_uid mismatch for socket {}: claimed='{}', authenticated='{}'",
                        sender_socket, chat_message->get_sender_uid(), authenticated_uid);
            return false;
        }

        // 2. メッセージを配信
        auto delivery_result = deliver_chat_message(chat_message);
        
        // 3. 確認応答を送信
        //    送信者が直後に切断した場合などACKが届かなくても、メッセージ自体は
        //    受信者に配信済み/配信予定のため、DB保存は必ず行う
        bool ack_sent = send_chat_acknowledgment(chat_message, delivery_result, sender_socket);
        if (!ack_sent) {
            LOG_WARNING("[ChatUseCase] Failed to send acknowledgment to sender for message ID: {}. Saving message anyway.",
                        chat_message->get_message_id());
        }
        
        // 4. メッセージをデータベースに保存（シーケンス採番不要、すでに deliver_chat_message で採番済み）
        if (!save_message_to_database(chat_message, original_json, delivery_result.room_sequence)) {
            return false;
        }
        return true;
        
    } catch (const std::exception& e) {
        handle_processing_error(e, "process_chat_message");
        return false;
    }
}


// ==================== ユーティリティメソッド ====================

json ChatUseCase::get_unreceived_messages(const std::string& uid, uint64_t last_received_message_id) {
    try {
        return _chatroom_repository_handler->get_unreceived_messages(uid, last_received_message_id);
    } catch (const std::exception& e) {
        handle_processing_error(e, "get_unreceived_messages");
        return json::object();
    }
}

// ==================== 内部ヘルパーメソッド ====================

bool ChatUseCase::save_message_to_database(const std::unique_ptr<ChatMessage>& chat_message, const json& original_json, std::uint64_t room_sequence) {
    try {
        // ルームIDの存在確認
        if (!_chatroom_repository_handler->chatroom_exists(chat_message->get_room_id())) {
            LOG_ERROR("[ChatUseCase] Room ID not found: {}", chat_message->get_room_id());
            return false;
        }
        
        // ISO 8601からMySQL形式に変換
        std::string mysql_timestamp = ServerTime::iso8601_to_mysql_datetime(chat_message->get_time_stamp());
        
        // データベースに保存
        bool save_success = _chatroom_repository_handler->insert_message(
            chat_message->get_message_id(),
            chat_message->get_room_id(),
            chat_message->get_sender_uid(),
            mysql_timestamp,
            original_json.dump(),
            room_sequence
        );
        
        if (save_success) {
            LOG_INFO("[ChatUseCase] Message successfully saved to database. ID: {}", chat_message->get_message_id());
        } else {
            LOG_ERROR("[ChatUseCase] Failed to save message to database. ID: {}", chat_message->get_message_id());
        }
        
        return save_success;
        
    } catch (const std::exception& e) {
        handle_processing_error(e, "save_message_to_database");
        return false;
    }
}

// n回目(1始まり)の再送までの待ち時間。それ以降は最後の値を使う
std::chrono::milliseconds ChatUseCase::resend_delay_for_attempt(int attempt)
{
    static const std::chrono::milliseconds kResendDelays[] = {
        std::chrono::seconds(1), std::chrono::seconds(3), std::chrono::seconds(5)
    };
    constexpr int kDelayCount = static_cast<int>(sizeof(kResendDelays) / sizeof(kResendDelays[0]));
    const int index = std::min(std::max(attempt, 1), kDelayCount) - 1;
    return kResendDelays[index];
}

// 配信に失敗した宛先ごとに、1回目の再送を予約する
void ChatUseCase::schedule_message_resend(const json& message_json, const std::vector<std::string>& target_uids)
{
    if (_max_resend_count <= 0 || target_uids.empty()) {
        return;
    }
    for (const auto& uid : target_uids) {
        LOG_INFO("[ChatUseCase] Scheduling message resend to user: {}", uid);
        schedule_resend_attempt(_delayed_task_runner, _message_sender, _user_repository_handler,
                                message_json, uid, /*attempt=*/1, _max_resend_count);
    }
}

// 1回分の再送を予約する。失敗したら次の再送を予約し直す(待機中はどのスレッドも塞がない)。
// ChatUseCase自体ではなく必要な依存だけを値でキャプチャし、予約中にUseCaseが破棄されても安全にする
void ChatUseCase::schedule_resend_attempt(
    std::weak_ptr<IDelayedTaskRunner> runner,
    std::shared_ptr<IMessageSender> message_sender,
    std::shared_ptr<UserRepositoryHandler> user_repository_handler,
    json message_json,
    std::string target_uid,
    int attempt,
    int max_attempts)
{
    auto runner_ptr = runner.lock();
    if (!runner_ptr) {
        return;
    }

    runner_ptr->run_after(resend_delay_for_attempt(attempt),
        [runner, message_sender, user_repository_handler,
         message_json = std::move(message_json), target_uid = std::move(target_uid), attempt, max_attempts]() mutable {
            try {
                // オフラインになった宛先には再送しない(DB保存済みのため次回SIGNIN時に受け取れる)
                if (user_repository_handler->get_user_by_id(target_uid) == nullptr) {
                    LOG_INFO("[ChatUseCase] User {} is offline. Stop resending (delivered via DB-backed sync).", target_uid);
                    return;
                }

                auto result = message_sender->deliver_p2p(message_json, target_uid);
                if (result.success) {
                    LOG_INFO("[ChatUseCase] Resend message to user {} succeeded on attempt {}", target_uid, attempt);
                    return;
                }

                if (attempt >= max_attempts) {
                    LOG_WARNING("[ChatUseCase] Resend message to user {} failed after {} attempts. Giving up (delivered via DB-backed sync).",
                                target_uid, attempt);
                    return;
                }

                LOG_DEBUG("[ChatUseCase] Resend message to user {} failed on attempt {}. Scheduling next attempt.", target_uid, attempt);
                schedule_resend_attempt(runner, message_sender, user_repository_handler,
                                        std::move(message_json), std::move(target_uid), attempt + 1, max_attempts);
            } catch (const std::exception& e) {
                LOG_ERROR("[ChatUseCase] Error in resend attempt {} to user {}: {}", attempt, target_uid, e.what());
            }
        });
}

bool ChatUseCase::advance_room_sequence(const std::string& room_id)
{
    std::uint64_t next_sequence = 0;
    if (!_chatroom_sequence_handler->increment_room_sequence(room_id, next_sequence)) {
        LOG_ERROR("[ChatUseCase] Failed to update room sequence. Room ID: {}", room_id);
        return false;
    }

    LOG_INFO("[ChatUseCase] Room sequence updated. Room ID: {}, Sequence: {}", room_id, next_sequence);
    return true;
}

void ChatUseCase::handle_processing_error(const std::exception& e, const std::string& operation_context) {
    LOG_ERROR("[ChatUseCase] Error in {}: {}", operation_context, e.what());
    
    // TODO: エラーメトリクスの収集、アラート送信等
}