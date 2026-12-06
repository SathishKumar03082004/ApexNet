#include <apexnet/apexnet.h>
#include <SFML/Graphics.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>

int main() {
    const char* host = std::getenv("APEXNET_SERVER");
    const char* account = std::getenv("APEXNET_USER");
    using Client = std::unique_ptr<apexnet_client, decltype(&apexnet_client_destroy)>;
    Client client(apexnet_client_create(host && *host ? host : "127.0.0.1", 45000,
        account && *account ? account : "player", std::getenv("APEXNET_KEY")), apexnet_client_destroy);
    if (!client) {
        std::cerr << apexnet_last_error() << '\n';
        return 1;
    }
    sf::RenderWindow window(sf::VideoMode(800, 600), "ApexNet SFML");
    window.setFramerateLimit(60);
    while (window.isOpen()) {
        sf::Event event{};
        while (window.pollEvent(event))
            if (event.type == sf::Event::Closed)
                window.close();
        if (!window.isOpen())
            break;
        std::uint8_t direction = 0;
        if (window.hasFocus()) {
            const auto left = sf::Keyboard::isKeyPressed(sf::Keyboard::A);
            const auto right = sf::Keyboard::isKeyPressed(sf::Keyboard::D);
            const auto up = sf::Keyboard::isKeyPressed(sf::Keyboard::W);
            const auto down = sf::Keyboard::isKeyPressed(sf::Keyboard::S);
            if (left != right) direction |= left ? APEXNET_LEFT : APEXNET_RIGHT;
            if (up != down) direction |= up ? APEXNET_UP : APEXNET_DOWN;
        }
        apexnet_client_set_input(client.get(), direction);
        if (apexnet_client_pump(client.get()) == APEXNET_FAILED) {
            std::cerr << apexnet_last_error() << '\n';
            return 1;
        }
        std::array<apexnet_entity, 300> entities{};
        const auto count = apexnet_client_entities(client.get(), entities.data(), entities.size());
        window.clear(sf::Color(16, 25, 36));
        for (std::size_t i = 0; i < std::min(count, entities.size()); ++i) {
            const auto& e = entities[i];
            sf::CircleShape marker(8.f);
            marker.setOrigin(8.f, 8.f);
            marker.setPosition(e.x_milli / 1000.f, e.y_milli / 1000.f);
            marker.setFillColor(e.id == apexnet_client_player_id(client.get()) ? sf::Color::Green
                : e.type == 1 ? sf::Color(100, 192, 235) : sf::Color::Yellow);
            window.draw(marker);
        }
        window.display();
    }
}
