using System;
using Godot;
using ApexNet;

public partial class ApexNetView : Node2D
{
    [Export] public string Address { get; set; } = "127.0.0.1";
    [Export(PropertyHint.Range, "1,65535")] public int Port { get; set; } = 45000;
    private Client client;
    private Entity[] entities = Array.Empty<Entity>();

    public override void _Ready()
    {
        try
        {
            client = new Client(Address, checked((ushort)Port),
                OS.HasEnvironment("APEXNET_USER") ? OS.GetEnvironment("APEXNET_USER") : "player",
                OS.GetEnvironment("APEXNET_KEY"));
        }
        catch (Exception error)
        {
            GD.PushError(error.Message);
            SetProcess(false);
        }
    }

    public override void _Process(double delta)
    {
        if (client == null) return;
        try
        {
            var movement = Input.GetVector("ui_left", "ui_right", "ui_up", "ui_down");
            Direction direction = Direction.None;
            if (movement.X < -0.25f) direction |= Direction.Left;
            if (movement.X > 0.25f) direction |= Direction.Right;
            if (movement.Y < -0.25f) direction |= Direction.Up;
            if (movement.Y > 0.25f) direction |= Direction.Down;
            client.SetInput(direction);
            client.Pump();
            entities = client.Entities();
            QueueRedraw();
        }
        catch (Exception error)
        {
            GD.PushError(error.Message);
            SetProcess(false);
        }
    }

    public override void _Draw()
    {
        var self = client == null ? 0 : client.PlayerId;
        foreach (var entity in entities)
            DrawCircle(new Vector2(entity.XMilli / 1000f, entity.YMilli / 1000f), 8f,
                entity.Id == self ? Colors.Chartreuse : entity.Type == 1 ? Colors.SkyBlue : Colors.Gold);
    }

    public override void _ExitTree()
    {
        if (client != null)
        {
            client.Dispose();
            client = null;
        }
    }
}
