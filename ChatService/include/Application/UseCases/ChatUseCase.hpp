#ifndef CHATUSECASE_HPP
#define CHATUSECASE_HPP

#include "Utils/common.hpp"
#include "Application/DTO/DeliveryResult.hpp"

class ChatMessage;
class ChatDeliveryMessage;
class ChatAckMessage;
class UserRepositoryHandler;
class ChatroomRepositoryHandler;
class IMessageSender;
class IDelayedTaskRunner;
class ChatroomSequenceHandler;

// チャットメッセージ処理結果
struct ChatMessageResult {
    bool success;
    int sent_count;
    std::vector<std::string> unsent_uids;
    std::string error_message;
};

class ChatUseCase {
private:
    // 依存関係 - インターフェースのみに依存
    std::shared_ptr<IMessageSender> _message_sender;
    std::shared_ptr<UserRepositoryHandler> _user_repository_handler;
    std::shared_ptr<ChatroomRepositoryHandler> _chatroom_repository_handler;
    std::shared_ptr<ChatroomSequenceHandler> _chatroom_sequence_handler;
    std::shared_ptr<IDelayedTaskRunner> _delayed_task_runner;

    // 設定(chat.confから取得)。リアルタイム配信に失敗した宛先への再送の最大回数
    int _max_resend_count;

public:
    // コンストラクタ・デストラクタ
    explicit ChatUseCase(
        std::shared_ptr<IMessageSender> message_sender,
        std::shared_ptr<UserRepositoryHandler> user_repository_handler,
        std::shared_ptr<ChatroomRepositoryHandler> chatroom_repository_handler,
        std::shared_ptr<ChatroomSequenceHandler> chatroom_sequence_handler,
        std::shared_ptr<IDelayedTaskRunner> delayed_task_runner,
        int max_resend_count
    );

    // n回目(1始まり)の再送を、前回からどれだけ待って実行するか
    static std::chrono::milliseconds resend_delay_for_attempt(int attempt);
    ~ChatUseCase();
    
    // ==================== チャットメッセージ処理 ====================
    
    // チャットメッセージの配信処理
    DeliveryResult deliver_chat_message(const std::unique_ptr<ChatMessage>& chat_message);
    
    // チャットメッセージの確認応答処理
    bool send_chat_acknowledgment(
        const std::unique_ptr<ChatMessage>& chat_message,
        const DeliveryResult& delivery_result,
        socket_t sender_socket
    );
    
    // チャットメッセージの完全処理（処理→配信→確認応答）
    bool process_chat_message(
        const json& original_json,
        socket_t sender_socket
    );
    
    // ==================== ユーティリティメソッド ====================
    
    // ユーティリティメソッド
    json get_unreceived_messages(const std::string& uid, uint64_t last_received_message_id);
    
    
private:
    // ==================== 内部ヘルパーメソッド ====================
    
    // データベース操作ヘルパー
    bool save_message_to_database(const std::unique_ptr<ChatMessage>& chat_message, const json& original_json, std::uint64_t room_sequence = 0);
    
    // 再送処理(待機はDelayedTaskRunnerに任せ、呼び出し元のスレッドはすぐに戻る)
    void schedule_message_resend(const json& message_json, const std::vector<std::string>& target_uids);
    static void schedule_resend_attempt(
        std::weak_ptr<IDelayedTaskRunner> runner,
        std::shared_ptr<IMessageSender> message_sender,
        std::shared_ptr<UserRepositoryHandler> user_repository_handler,
        json message_json,
        std::string target_uid,
        int attempt,
        int max_attempts);

    bool advance_room_sequence(const std::string& room_id);
    
    // エラーハンドリング
    void handle_processing_error(const std::exception& e, const std::string& operation_context);
};

#endif // CHATUSECASE_HPP